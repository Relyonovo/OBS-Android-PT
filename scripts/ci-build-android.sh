#!/usr/bin/env bash
# CI 用的一站式 Android APK 构建（在已就位的 Ubuntu / workflow runner 上运行）。
#
#   bash scripts/ci-build-android.sh               完整：环境校验 → 依赖 → OBS → 打包 → 签名
#   bash scripts/ci-build-android.sh configure     只跑 CMake configure（快速验证 CMake 改动）
#
# 与 scripts/build-frontend-apk-wsl.sh 的分工：那个读 ~/.obs-android-env.sh，给本地开发机用；
# 本脚本假设环境已由 workflow（或宿主）准备好，不再自带兜底下载逻辑，缺工具时直接失败退出。
#
# 环境变量（默认值来自 scripts/toolchain-versions.env）：
#   NDK_VERSION     校验已有 NDK 的 Pkg.ReleaseName
#   QT_VERSION      Qt 版本
#   GRADLE_VERSION  Gradle 版本（默认读 toolchain-versions.env；传 system 可接受 PATH 上 >=9.0 的任意版本；也可直接传 GRADLE_BIN）
#   BUILD_TOOLS     Android build-tools 版本
#   PLATFORM        Android SDK platform（如 android-36）
#   JOBS            默认 nproc
#   QT_ROOT         Qt 安装位置，默认 $HOME/Qt
#   DL_ROOT         依赖源码临时下载位置（不缓存），默认 $ROOT/../obs-dl
#   SIGN_KEYSTORE   给了且文件存在就签名；否则只出未签名包
#   SIGN_KEY_ALIAS / SIGN_STORE_PASS / SIGN_KEY_PASS  签名三件套
set -euo pipefail

STEP="${1:-all}"
ABI=arm64-v8a
API="${API:-29}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="${OBS_SOURCE_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)}"

while IFS='=' read -r _k _v || [ -n "$_k" ]; do
    case "$_k" in ''|'#'*) continue ;; esac
    [ -n "${!_k+x}" ] || export "$_k=$_v"
done < "$SCRIPT_DIR/toolchain-versions.env"

NDK_VERSION="${NDK_VERSION:-r30}"
QT_VERSION="${QT_VERSION:-6.12.0}"
GRADLE_VERSION="${GRADLE_VERSION:-9.5.1}"
BUILD_TOOLS="${BUILD_TOOLS:-${BUILD_TOOLS_VERSION:-36.0.0}}"
PLATFORM="${PLATFORM:-android-${COMPILE_SDK_VERSION:-36}}"
JDK_VERSION="${JDK_VERSION:-21}"
JOBS="${JOBS:-$(nproc)}"
QT_ROOT="${QT_ROOT:-$HOME/Qt}"
DL_ROOT="${DL_ROOT:-$ROOT/../obs-dl}"

# 语义化版本比较：$1 >= $2 返回 0。
version_ge() {
    [ "$(printf '%s\n%s\n' "$2" "$1" | sort -V | head -1)" = "$2" ]
}

resolve_sdk() {
    local cand
    for cand in "${ANDROID_SDK_ROOT:-}" "${ANDROID_HOME:-}" "/usr/local/lib/android/sdk"; do
        [ -n "$cand" ] || continue
        if [ -f "$cand/platforms/$PLATFORM/android.jar" ] &&
           [ -x "$cand/build-tools/$BUILD_TOOLS/apksigner" ]; then
            echo "$cand"
            return 0
        fi
    done
    return 1
}

ndk_matches_version() {
    local dir="$1"
    [ -n "$dir" ] && [ -f "$dir/source.properties" ] || return 1
    grep -Eq "^Pkg\.ReleaseName *= *${NDK_VERSION}[[:space:]]*$" "$dir/source.properties"
}

resolve_ndk() {
    if [ -n "${NDK:-}" ] && [ -f "$NDK/source.properties" ]; then
        echo "$NDK"
        return 0
    fi
    local cand
    # Runner 默认会把 ANDROID_NDK_ROOT 指到旧版本（如 r27d），必须校验 Pkg.ReleaseName == NDK_VERSION。
    for cand in \
        "${ANDROID_NDK_ROOT:-}" \
        "${ANDROID_NDK_HOME:-}" \
        "${ANDROID_NDK_LATEST_HOME:-}" \
        "$SDK"/ndk/* \
        /usr/local/lib/android/sdk/ndk/*; do
        if ndk_matches_version "$cand"; then
            echo "$cand"
            return 0
        fi
    done
    return 1
}

QT="$QT_ROOT/$QT_VERSION"
HOST="$QT/gcc_64"
SDK="$(resolve_sdk || true)"
NDK="$(resolve_ndk || true)"
BUILD_DIR="$ROOT/build-fe-$ABI-ci"
PREFIX="$ROOT/deps-android/prebuilt/$ABI"
LIBDATACHANNEL_REF=v0.24.2
LIBDATACHANNEL_COMMIT=4e4f4892dccb2a57fe3a490d0c9d958de4244e74
LIBDATACHANNEL_SOURCE="$DL_ROOT/libdatachannel-$LIBDATACHANNEL_COMMIT"

export ANDROID_SDK_ROOT="$SDK"
export ANDROID_HOME="$SDK"
export ANDROID_NDK_ROOT="$NDK"
export ANDROID_NDK_HOME="$NDK"
export ANDROID_NDK="$NDK"
if [ -z "${JAVA_HOME:-}" ]; then
    for _jvm in \
        "/usr/lib/jvm/temurin-${JDK_VERSION}-jdk-amd64" \
        "/usr/lib/jvm/java-${JDK_VERSION}-openjdk-amd64" \
        /usr/lib/jvm/temurin-17-jdk-amd64 \
        /usr/lib/jvm/java-17-openjdk-amd64; do
        [ -d "$_jvm" ] && { JAVA_HOME="$_jvm"; break; }
    done
fi
export JAVA_HOME="${JAVA_HOME:-/usr/lib/jvm/java-${JDK_VERSION}-openjdk-amd64}"
# 尊重调用方或 setup-gradle 管理的标准 ~/.gradle。
export GRADLE_USER_HOME="${GRADLE_USER_HOME:-$HOME/.gradle}"
export PATH="$SDK/platform-tools:$SDK/cmdline-tools/latest/bin:$JAVA_HOME/bin:$PATH"

log() { echo ""; echo "########## $* ##########"; }

# ccache：仅缓存 OBS 主体与插件编译产物（deps 产物另由 obsdeps 缓存，不混入以防超出 CI 配额淘汰）。
# COMPILERCHECK=content 是因为 NDK 是解压出来的，不同 runner 上 mtime 不同。
setup_ccache() {
    if ! command -v ccache >/dev/null 2>&1; then
        log "ccache 未安装，跳过编译缓存"
        return 0
    fi
    export USE_CCACHE=1
    export CCACHE_DIR="${CCACHE_DIR:-$HOME/.ccache}"
    export CCACHE_BASEDIR="${CCACHE_BASEDIR:-$ROOT}"
    export CCACHE_NOHASHDIR=true
    export CCACHE_COMPILERCHECK=content
    export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-512M}"
    export CCACHE_COMPRESS=true
    export CCACHE_COMPRESSLEVEL="${CCACHE_COMPRESSLEVEL:-6}"
    export CCACHE_SLOPPINESS="time_macros,include_file_mtime,include_file_ctime"
    ccache -z >/dev/null 2>&1 || true
    log "ccache 已启用：$(ccache --version | head -1) dir=$CCACHE_DIR max=$CCACHE_MAXSIZE"
}

# ---------------------------------------------------------------- 工具链校验

check_cmake() {
    command -v cmake >/dev/null 2>&1 || { echo "FATAL: 找不到 cmake" >&2; exit 1; }
    local sys_ver
    sys_ver="$(cmake --version 2>/dev/null | sed -n 's/^cmake version //p' | head -1)"
    if [ -z "$sys_ver" ] || ! version_ge "$sys_ver" "3.28"; then
        echo "FATAL: CMake 版本不足（需要 >= 3.28，当前：${sys_ver:-unknown}）" >&2
        exit 1
    fi
    echo "CMake     : $sys_ver ($(command -v cmake))"
    command -v swig >/dev/null 2>&1 || { echo "FATAL: 找不到 swig（ENABLE_SCRIPTING_LUA=ON 需要宿主 swig）" >&2; exit 1; }
    echo "SWIG      : $(swig -version 2>/dev/null | awk '/SWIG Version/{print $3; exit}') ($(command -v swig))"
}

check_ndk() {
    if [ -z "$NDK" ] || [ ! -f "$NDK/source.properties" ]; then
        echo "FATAL: 找不到匹配 NDK_VERSION=$NDK_VERSION 的 NDK（请确认 runner 预装或设置 NDK）" >&2
        exit 1
    fi
    echo "NDK       : $NDK"
}

check_qt() {
    if [ ! -d "$QT/android_arm64_v8a" ] || [ ! -x "$HOST/bin/androiddeployqt" ]; then
        echo "FATAL: Qt $QT_VERSION 未就位：$QT（请先安装 android_arm64_v8a 与 gcc_64 到 QT_ROOT）" >&2
        exit 1
    fi
    echo "Qt        : $QT"
    probe_host_tools
}

# 宿主工具自检。**这是为了 fail fast**：宿主 uic/moc 缺共享库时，CMake 要到 AutoUic
# 阶段才报错（那时已跑完依赖构建，几十分钟），而这里在工具链装配阶段就能撞出来（秒级）。
#
# 判据是**动态链接器能不能加载它**，不是退出码：这些工具对 --version/--help 的返回码
# 并不统一（androiddeployqt --help 就返回 1），用 `|| exit 1` 会把能跑的工具判成坏的
# 所以：**能加载 = 输出里有该工具自己的字样**；加载失败 = 输出里出现
# "error while loading shared libraries" / "cannot open shared object"。
probe_host_tools() {
    log "自检宿主 Qt 工具（uic/moc/rcc/androiddeployqt）"
    local tool p out
    for tool in uic moc rcc androiddeployqt; do
        p=""
        for cand in "$HOST/libexec/$tool" "$HOST/bin/$tool"; do
            [ -x "$cand" ] && { p="$cand"; break; }
        done
        if [ -z "$p" ]; then
            echo "FATAL: 找不到宿主 Qt 工具 $tool（$HOST）" >&2
            exit 1
        fi
        # --version/--help 都可能非零退出，所以不判退出码，只收输出。
        out="$("$p" --version 2>&1 || true)"
        [ -n "$out" ] || out="$("$p" --help 2>&1 || true)"
        case "$out" in
        *"error while loading shared libraries"*|*"cannot open shared object file"*)
            echo "FATAL: $tool 起不来（共享库缺失）—— 下面是它的原始报错：" >&2
            printf '  %s\n' "$out" | head -3 >&2
            exit 1
            ;;
        esac
        echo "  OK   $tool"
    done
}

check_sdk() {
    if [ -z "$SDK" ] ||
       [ ! -f "$SDK/platforms/$PLATFORM/android.jar" ] ||
       [ ! -x "$SDK/build-tools/$BUILD_TOOLS/apksigner" ] ||
       [ ! -x "$SDK/platform-tools/adb" ]; then
        echo "FATAL: Android SDK 缺组件（需要 $PLATFORM / build-tools $BUILD_TOOLS / platform-tools；SDK=${SDK:-unset}）" >&2
        exit 1
    fi
    echo "SDK       : $SDK ($PLATFORM / build-tools $BUILD_TOOLS)"
    # Gradle/AGP 需要按 revision 在 $SDK/ndk/<rev> 找到 NDK。
    local rev
    rev="$(sed -n 's/^Pkg\.Revision *= *//p' "$NDK/source.properties" | tr -d ' \r')"
    if [ -n "$rev" ] && [ ! -d "$SDK/ndk/$rev" ]; then
        echo "FATAL: SDK 布局缺少 NDK 目录 $SDK/ndk/$rev（实际 NDK 在 $NDK）" >&2
        exit 1
    fi
}

GRADLE_BIN="${GRADLE_BIN:-}"
check_gradle() {
    if [ -n "$GRADLE_BIN" ]; then
        [ -x "$GRADLE_BIN" ] || { echo "FATAL: GRADLE_BIN 不可执行：$GRADLE_BIN" >&2; exit 1; }
        echo "Gradle    : $GRADLE_BIN"
        return
    fi
    local sys_bin sys_ver=""
    sys_bin="$(command -v gradle 2>/dev/null || true)"
    [ -n "$sys_bin" ] || { echo "FATAL: PATH 上找不到 gradle" >&2; exit 1; }
    sys_ver="$("$sys_bin" --version 2>/dev/null | awk '/^Gradle /{print $2; exit}')"
    if [ "$GRADLE_VERSION" != "system" ] && [ "$sys_ver" != "$GRADLE_VERSION" ]; then
        echo "FATAL: Gradle 版本不匹配（要求：$GRADLE_VERSION，实际：${sys_ver:-unknown} @ $sys_bin）" >&2
        exit 1
    fi
    if [ -n "$sys_ver" ] && ! version_ge "$sys_ver" "9.0"; then
        echo "FATAL: Gradle 版本过低（需要 >= 9.0，当前：$sys_ver @ $sys_bin）" >&2
        exit 1
    fi
    GRADLE_BIN="$sys_bin"
    echo "Gradle    : ${sys_ver:-unknown} ($GRADLE_BIN)"
}

# ---------------------------------------------------------------- 依赖

verify_deps_complete() {
    [ -f "$PREFIX/.deps-complete" ] &&
    [ -f "$PREFIX/lib/libavcodec.a" ] &&
    [ -f "$PREFIX/lib/cmake/OpenSSL/OpenSSLConfig.cmake" ] &&
    [ -f "$PREFIX/lib/libusb-1.0.a" ] &&
    [ -f "$PREFIX/lib/libturbojpeg.a" ] &&
    [ -f "$PREFIX/share/cmake/nlohmann_json/nlohmann_jsonConfig.cmake" ] &&
    ( [ -f "$PREFIX/lib/libluajit-5.1.a" ] || [ -f "$PREFIX/lib/libluajit.a" ] ) &&
    [ -f "$PREFIX/include/luajit-2.1/luajit.h" ] &&
    [ -f "$PREFIX/lib/libfdk-aac.a" ] &&
    [ -f "$PREFIX/include/fdk-aac/aacenc_lib.h" ]
}

build_deps() {
    if verify_deps_complete; then
        echo "依赖产物已在位：$PREFIX（缓存命中，跳过源码构建）"
        return
    fi
    log "拉取依赖源码"
    ( cd "$ROOT/deps-android" && bash fetch.sh )
    log "交叉编译依赖（含 FFmpeg/x264，最慢的一环）"
    ( cd "$ROOT/deps-android" && NDK="$NDK" API="$API" JOBS="$JOBS" USE_CCACHE=0 bash build.sh "$ABI" )
    verify_deps_complete || { echo "FATAL: 依赖产物不完整：$PREFIX" >&2; exit 1; }
}

fetch_libdatachannel() {
    mkdir -p "$DL_ROOT"
    if [ ! -e "$LIBDATACHANNEL_SOURCE/.git" ]; then
        git clone --depth 1 --branch "$LIBDATACHANNEL_REF" \
            https://github.com/paullouisageneau/libdatachannel.git "$LIBDATACHANNEL_SOURCE"
    fi
    if [ "$(git -C "$LIBDATACHANNEL_SOURCE" rev-parse HEAD)" != "$LIBDATACHANNEL_COMMIT" ]; then
        echo "FATAL: libdatachannel checkout does not match $LIBDATACHANNEL_COMMIT" >&2
        return 1
    fi
    git -C "$LIBDATACHANNEL_SOURCE" submodule update --init --recursive --depth 1
}

OBS_WEBSOCKET_COMMIT="bbd1ef0af54598f3f9f105b2d1a79986afcfa910"
OBS_WEBSOCKET_SOURCE="${OBS_ANDROID_WEBSOCKET_SOURCE:-$DL_ROOT/obs-websocket}"
OBS_WEBSOCKET_DEPS_DIR="${OBS_ANDROID_WEBSOCKET_DEPS_DIR:-$DL_ROOT/obs-websocket-deps}"

fetch_obs_websocket() {
    mkdir -p "$DL_ROOT" "$OBS_WEBSOCKET_DEPS_DIR"
    if [ ! -f "$OBS_WEBSOCKET_SOURCE/CMakeLists.txt" ]; then
        git clone --depth 1 https://github.com/obsproject/obs-websocket.git "$OBS_WEBSOCKET_SOURCE"
        if [ "$(git -C "$OBS_WEBSOCKET_SOURCE" rev-parse HEAD)" != "$OBS_WEBSOCKET_COMMIT" ]; then
            git -C "$OBS_WEBSOCKET_SOURCE" fetch --depth 1 origin "$OBS_WEBSOCKET_COMMIT"
            git -C "$OBS_WEBSOCKET_SOURCE" checkout --detach "$OBS_WEBSOCKET_COMMIT"
        fi
    fi
    if [ ! -f "$OBS_WEBSOCKET_DEPS_DIR/json/single_include/nlohmann/json.hpp" ]; then
        git clone --depth 1 --branch v3.11.3 https://github.com/nlohmann/json.git "$OBS_WEBSOCKET_DEPS_DIR/json"
    fi
    if [ ! -f "$OBS_WEBSOCKET_DEPS_DIR/asio/asio/include/asio.hpp" ]; then
        git clone --depth 1 --branch asio-1-30-2 https://github.com/chriskohlhoff/asio.git "$OBS_WEBSOCKET_DEPS_DIR/asio"
    fi
    if [ ! -f "$OBS_WEBSOCKET_DEPS_DIR/websocketpp/websocketpp/server.hpp" ]; then
        git clone --depth 1 --branch 0.8.2 https://github.com/zaphoyd/websocketpp.git "$OBS_WEBSOCKET_DEPS_DIR/websocketpp"
    fi
    if [ ! -f "$OBS_WEBSOCKET_DEPS_DIR/qrcodegencpp/cpp/qrcodegen.cpp" ]; then
        git clone --depth 1 --branch v1.8.0 https://github.com/nayuki/QR-Code-generator.git "$OBS_WEBSOCKET_DEPS_DIR/qrcodegencpp"
    fi
    local ws_patch="$ROOT/scripts/android-native-deps/obs-websocket-android-connectinfo.patch"
    if [ -f "$ws_patch" ]; then
        if git -C "$OBS_WEBSOCKET_SOURCE" apply --reverse --check "$ws_patch" >/dev/null 2>&1; then
            echo "obs-websocket Android ConnectInfo patch already applied"
        else
            git -C "$OBS_WEBSOCKET_SOURCE" apply "$ws_patch"
            echo "Applied obs-websocket Android ConnectInfo patch"
        fi
    fi
}

# ---------------------------------------------------------------- OBS

configure_obs() {
    log "CMake configure"
    rm -rf "$BUILD_DIR"
    local -a cc_launcher=()
    if [ "${USE_CCACHE:-0}" = "1" ] && command -v ccache >/dev/null 2>&1; then
        cc_launcher=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
    fi
    local -a qtbase_args=()
    if [ -s "$QT/qtbase-v$QT_VERSION.tar.gz" ]; then
        qtbase_args=(-DOBS_QTBASE_ARCHIVE="$QT/qtbase-v$QT_VERSION.tar.gz")
    fi
    cmake -S "$ROOT/obs-studio" -B "$BUILD_DIR" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI="$ABI" \
        -DANDROID_PLATFORM="android-$API" \
        -DANDROID_STL=c++_shared \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DHAS_INTERPROCEDURAL_OPTIMIZATION=OFF \
        -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O2 -g0 -DNDEBUG" \
        -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O2 -g0 -DNDEBUG" \
        -DCMAKE_PREFIX_PATH="$PREFIX;$QT/android_arm64_v8a" \
        -DQT_HOST_PATH="$HOST" \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DENABLE_CORE_MODULES=ON \
        -DENABLE_FRONTEND=ON \
        -DENABLE_SCRIPTING=ON \
        -DENABLE_SCRIPTING_LUA=ON \
        -DENABLE_SCRIPTING_PYTHON=OFF \
        -DENABLE_LIBFDK=ON \
        -DENABLE_HEVC=ON \
        -DENABLE_WEBRTC=ON \
        -DENABLE_WEBSOCKET=ON \
        -DOBS_ANDROID_LIBDATACHANNEL_SOURCE="$LIBDATACHANNEL_SOURCE" \
        -DOBS_ANDROID_WEBSOCKET_SOURCE="$OBS_WEBSOCKET_SOURCE" \
        -DOBS_ANDROID_WEBSOCKET_DEPS_DIR="$OBS_WEBSOCKET_DEPS_DIR" \
        -DOpenSSL_DIR="$PREFIX/lib/cmake/OpenSSL" \
        -DANDROID_SDK_ROOT="$SDK" \
        -DOBS_ANDROID_COMPILE_SDK_VERSION="${PLATFORM#android-}" \
        -DCMAKE_INSTALL_PREFIX="$BUILD_DIR/install" \
        "${qtbase_args[@]}" \
        "${cc_launcher[@]}"
}

build_obs() {
    log "构建整树（-j$JOBS）"
    cmake --build "$BUILD_DIR" -j"$JOBS"
    if [ "${USE_CCACHE:-0}" = "1" ] && command -v ccache >/dev/null 2>&1; then
        ccache -s || true
    fi
}

package_apk() {
    log "打包与预验（stage → androiddeployqt → Qt jar → Gradle → 验包）"
    local pkg_source="$ROOT/obs-studio/frontend/cmake/android"
    python3 "$SCRIPT_DIR/package-android-apk.py" \
        --build-dir "$BUILD_DIR" \
        --package-source "$pkg_source" \
        --abi "$ABI" \
        --qt-version "$QT_VERSION" \
        --qt-android-dir "$QT/android_arm64_v8a" \
        --qt-host-dir "$HOST" \
        --sdk "$SDK" \
        --ndk "$NDK" \
        --java-home "$JAVA_HOME" \
        --gradle "$GRADLE_BIN" \
        --android-platform "$PLATFORM" \
        --build-tools "$BUILD_TOOLS" \
        --clean-intermediates \
        --gradle-parallel \
        --verify-unsigned \
        --require-whip \
        --require-nondebuggable \
        --unsigned-apk-out "$BUILD_DIR/.unsigned-apk-path"
    local apk
    apk="$(cat "$BUILD_DIR/.unsigned-apk-path")"
    echo "  未签名 APK：$apk"
}

sign_apk() {
    local apk out
    apk="$(cat "$BUILD_DIR/.unsigned-apk-path")"
    out="$BUILD_DIR/OBS-Android-$ABI-release.apk"

    if [ -z "${SIGN_KEYSTORE:-}" ] || [ ! -f "$SIGN_KEYSTORE" ]; then
        log "未提供签名密钥 —— 只产出未签名 APK"
        echo "  提示：release 包必须签名才能安装。本地先生成密钥（scripts/generate-release-key.sh），"
        echo "        或把 base64 密钥配进 GitHub Secrets，然后重跑。"
        echo "$apk" > "$BUILD_DIR/.final-apk-path"
        return
    fi

    # 少了任何一件签名参数都不要"先出个包"——那会产出一个装不上的 release APK，
    # 而且失败会晚到用户手上才暴露。
    : "${SIGN_KEY_ALIAS:?给了 SIGN_KEYSTORE 就必须给 SIGN_KEY_ALIAS}"
    : "${SIGN_STORE_PASS:?给了 SIGN_KEYSTORE 就必须给 SIGN_STORE_PASS}"
    : "${SIGN_KEY_PASS:?给了 SIGN_KEYSTORE 就必须给 SIGN_KEY_PASS}"

    log "zipalign（-P 16：16 KB 页对齐，Android 15+ 对 .so 的硬要求）"
    local aligned="$BUILD_DIR/aligned.apk"
    "$SDK/build-tools/$BUILD_TOOLS/zipalign" -f -P 16 4 "$apk" "$aligned"

    log "apksigner 签名"
    "$SDK/build-tools/$BUILD_TOOLS/apksigner" sign \
        --ks "$SIGN_KEYSTORE" \
        --ks-key-alias "$SIGN_KEY_ALIAS" \
        --ks-pass "pass:$SIGN_STORE_PASS" \
        --key-pass "pass:$SIGN_KEY_PASS" \
        --out "$out" "$aligned"

    log "校验（签名 + 对齐）"
    "$SDK/build-tools/$BUILD_TOOLS/apksigner" verify --verbose "$out"
    "$SDK/build-tools/$BUILD_TOOLS/zipalign" -c -P 16 -v 4 "$out" | tail -3

    echo "$out" > "$BUILD_DIR/.final-apk-path"
    echo "  已签名 APK：$out"
    sha256sum "$out"
    du -h "$out" | cut -f1 | xargs echo "  大小："
}

# ---------------------------------------------------------------- main

setup_ccache

log "环境与工具链校验"
echo "repo      : $ROOT"
echo "downloads : $DL_ROOT"
echo "jobs      : $JOBS"
echo "gradle    : $GRADLE_VERSION (user_home=$GRADLE_USER_HOME)"

command -v java >/dev/null 2>&1 || { echo "FATAL: 找不到 java（JAVA_HOME=${JAVA_HOME:-unset}）" >&2; exit 1; }
java -version 2>&1 | head -1

check_cmake
check_ndk
check_qt
check_sdk
check_gradle

"$GRADLE_BIN" --version | awk '/^Gradle /{print $0; exit}'

build_deps
fetch_libdatachannel
fetch_obs_websocket

configure_obs
[ "$STEP" = "configure" ] && { log "只配置，完成"; exit 0; }

build_obs
package_apk
sign_apk

log "完成"
