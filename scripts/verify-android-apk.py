#!/usr/bin/env python3
"""Inspect an Android test APK's manifest, native binaries and generated Java classes."""
import argparse
import hashlib
import os
import re
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
from zipfile import BadZipFile, ZipFile

REQUIRED = {
    'libobs_arm64-v8a.so': set(),
    'liblibobs.so': {'obs_android_get_java_vm', 'obs_android_set_java_vm',
                     'obs_source_draw_async_frame', 'obs_android_screen_request_consent',
                     'obs_android_storage_open', 'obs_android_set_storage_open',
                     'gs_android_encoder_surface_create',
                     'gs_android_encoder_surface_submit', 'gs_android_external_texture_create',
                     'obs_android_get_app_context', 'obs_android_set_app_context'},
    'libobs-opengl.so': {'device_android_encoder_surface_create', 'device_android_encoder_surface_submit',
                         'device_android_external_texture_create', 'device_android_external_texture_render'},
    'android-mediacodec.so': {'obs_module_load'},
    'android-browser.so': {'obs_module_load'},
    'android-screen.so': {'obs_module_load'},
    'android-capture.so': {'obs_module_load'},
    'android-camera.so': {'obs_module_load'},
    'android-ndi.so': {'obs_module_load'},
    'obs-ffmpeg.so': {'obs_module_load'},
}
IMPORTED = {
    'android-capture.so': {'obs_source_output_video', 'obs_source_set_async_unbuffered'},
    'android-camera.so': {'obs_android_get_java_vm', 'obs_android_get_app_context'},
    'android-ndi.so': {'obs_android_get_java_vm', 'obs_android_get_app_context'},
    'obs-ffmpeg.so': {'obs_android_get_java_vm', 'obs_android_storage_open'},
    'libobs_arm64-v8a.so': {'obs_android_set_java_vm', 'obs_android_set_app_context',
                           'obs_android_set_storage_open'},
    'android-screen.so': {'obs_android_screen_request_consent', 'obs_android_screen_open_dev_settings',
                          'obs_source_draw_async_frame', 'obs_android_get_java_vm', 'obs_android_get_app_context',
                          'AImageReader_acquireNextImageAsync', 'gs_android_external_texture_render_fenced'},
    'android-mediacodec.so': {'gs_android_encoder_surface_create', 'gs_android_encoder_surface_submit'},
    'android-browser.so': {'obs_android_get_java_vm', 'obs_android_get_app_context',
                           'gs_android_external_texture_render_fenced'},
}
PERMISSIONS = {'android.permission.INTERNET', 'android.permission.RECORD_AUDIO', 'android.permission.CAMERA',
               'android.permission.SYSTEM_ALERT_WINDOW',
               'android.permission.FOREGROUND_SERVICE', 'android.permission.FOREGROUND_SERVICE_MEDIA_PROJECTION'}
CLASSES = (b'Lcom/obsproject/studio/ObsCodecCapabilities;', b'Lcom/obsproject/studio/ObsBrowserHost;',
           b'Lcom/obsproject/studio/ObsStorageHost;', b'Lcom/obsproject/studio/ObsProjectionHost;',
           b'Lcom/obsproject/studio/ObsProjectionConsentActivity;', b'Lcom/obsproject/studio/ObsProjectionAudio;',
           b'Lcom/obsproject/studio/ObsProjectionSession;',
           b'Lcom/obsproject/studio/ObsCameraHost;',
           b'Lcom/obsproject/studio/ObsForegroundService;', b'Lcom/obsproject/studio/ObsFloatingControlsHost;',
           b'Lcom/obsproject/studio/ObsNdiHost;', b'Lcom/obsproject/studio/ObsNdiRuntimeInstaller;', b'Lcom/obsproject/studio/ObsUsbAudioMatcher;')
QUICK_CONTROL_DEX_SYMBOLS = (
    b'nativeOnNotificationAction', b'setNativeActionReady', b'setQuickActionsEnabled',
    b'setAppForeground', b'needsRetry', b'postBackgroundAlert',
    b'canDrawOverlays', b'requestOverlayPermission', b'syncState', b'shutdown',
)


def run_tool(argv):
    completed = subprocess.run([str(x) for x in argv], capture_output=True, encoding='utf-8', errors='replace', check=True)
    return completed.stdout


def parse_int_expr(expr: str) -> int:
    expr = expr.strip()
    m = re.fullmatch(r'(\d+)\s*<<\s*(\d+)', expr)
    if m:
        return int(m.group(1)) << int(m.group(2))
    return int(expr, 0)


def check_quick_action_contract(repo_root: Path):
    """Verify C++ and Java quick-action codes and status flag bits stay in lockstep."""
    hpp = repo_root / 'obs-studio/frontend/widgets/OBSAndroidKeepAlive.hpp'
    java = repo_root / 'obs-studio/frontend/cmake/android/java/com/obsproject/studio/ObsForegroundService.java'
    if not hpp.is_file() or not java.is_file():
        return []
    hpp_text = hpp.read_text(encoding='utf-8')
    java_text = java.read_text(encoding='utf-8')
    cpp_flags = {m.group(1): parse_int_expr(m.group(2))
                 for m in re.finditer(r'\bOBS_ANDROID_NOTIF_FLAG_([A-Z0-9_]+)\s*=\s*([^,;\n]+)', hpp_text)}
    java_flags = {m.group(1): parse_int_expr(m.group(2))
                  for m in re.finditer(r'\bACTION_FLAG_([A-Z0-9_]+)\s*=\s*([^;]+);', java_text)}
    cpp_actions = {m.group(1): parse_int_expr(m.group(2))
                   for m in re.finditer(r'\bOBS_ANDROID_NOTIF_ACTION_([A-Z0-9_]+)\s*=\s*([^,;\n]+)', hpp_text)}
    java_actions = {m.group(1): parse_int_expr(m.group(2))
                    for m in re.finditer(r'\bACTION_(?!FLAG_)([A-Z0-9_]+)\s*=\s*([^;]+);', java_text)}
    problems = []
    if not cpp_flags or cpp_flags != java_flags:
        problems.append(f'quick-action flag bit mismatch between C++ ({cpp_flags}) and Java ({java_flags})')
    if not cpp_actions or cpp_actions != java_actions:
        problems.append(f'quick-action code mismatch between C++ ({cpp_actions}) and Java ({java_actions})')
    return problems


def missing_notification_locales(aapt, apk, android_source):
    expected = {path.parent.name.removeprefix('values-')
                for path in (android_source / 'res').glob('values-*/strings.xml')}
    if not expected:
        return set()
    aapt2 = aapt.with_name('aapt2' + aapt.suffix)
    dump = run_tool([aapt2, 'dump', 'resources', apk])
    entry = re.search(r'^\s*resource 0x[0-9a-f]+ string/obs_keepalive_notification_text\n(.*?)(?=^\s*resource |\Z)',
                      dump, re.MULTILINE | re.DOTALL)
    packaged = set(re.findall(r'^\s*\(([^)]+)\)', entry[1], re.MULTILINE)) if entry else set()
    return expected - packaged


def dynamic_symbols(text):
    defined, undefined = set(), set()
    for line in text.splitlines():
        fields = line.split()
        if len(fields) < 8 or not fields[0].endswith(':') or not fields[0][:-1].isdigit():
            continue
        name = fields[7].split('@', 1)[0]
        (undefined if fields[6] == 'UND' else defined).add(name)
    return defined, undefined


def check_elf_header(data):
    # EI_CLASS=2 (64-bit), EI_DATA=1 (little endian), e_machine=183 (AArch64).
    return len(data) >= 20 and data[:4] == b'\x7fELF' and data[4] == 2 and data[5] == 1 and struct.unpack_from('<H', data, 18)[0] == 183


def load_toolchain_versions():
    env_file = Path(__file__).with_name('toolchain-versions.env')
    versions = {}
    if env_file.is_file():
        for raw in env_file.read_text(encoding='utf-8').splitlines():
            line = raw.strip()
            if line and not line.startswith('#') and '=' in line:
                k, v = line.split('=', 1)
                versions[k.strip()] = v.strip()
    return versions


def _version_sort_key(name: str):
    return tuple(int(part) if part.isdigit() else part.lower() for part in re.split(r'(\d+)', name))


def default_sdk_dir(tools_root: Path, build_tools: str = '') -> Path:
    aapt_name = 'aapt.exe' if os.name == 'nt' else 'aapt'
    for env_var in ('ANDROID_SDK_ROOT', 'ANDROID_HOME'):
        sdk_env = os.environ.get(env_var)
        if sdk_env:
            candidate = Path(sdk_env)
            if build_tools:
                if (candidate / 'build-tools' / build_tools / aapt_name).is_file():
                    return candidate
            elif (candidate / 'build-tools').is_dir() and (candidate / 'platforms').is_dir():
                return candidate
    return tools_root / 'android-sdk'


def _ndk_revision_matches(ndk_dir: Path, major: str) -> bool:
    props = ndk_dir / 'source.properties'
    if not props.is_file():
        return False
    if not major:
        return True
    for line in props.read_text(encoding='utf-8', errors='replace').splitlines():
        m = re.match(r'^Pkg\.Revision\s*=\s*(.+)$', line.strip())
        if m:
            return m.group(1).strip().startswith(f'{major}.')
    return False


def default_ndk_dir(tools_root: Path, ndk_version: str, build_tools: str = '') -> Path:
    m = re.match(r'^[rR]?(\d+)', ndk_version)
    major = m.group(1) if m else ''
    env_candidates = []
    for env_var in ('ANDROID_NDK_ROOT', 'ANDROID_NDK_HOME'):
        ndk_env = os.environ.get(env_var)
        if ndk_env:
            p = Path(ndk_env)
            if (p / 'source.properties').is_file():
                if _ndk_revision_matches(p, major):
                    return p
                env_candidates.append(p)
    sdk_ndk_root = default_sdk_dir(tools_root, build_tools) / 'ndk'
    sdk_candidates = []
    if sdk_ndk_root.is_dir():
        sdk_candidates = [p for p in sdk_ndk_root.iterdir() if p.is_dir() and (p / 'source.properties').is_file()]
        preferred = sorted([p for p in sdk_candidates if _ndk_revision_matches(p, major)],
                           key=lambda p: _version_sort_key(p.name), reverse=True)
        if preferred:
            return preferred[0]
    legacy = tools_root / 'ndk' / f'android-ndk-{ndk_version}'
    if (legacy / 'source.properties').is_file():
        return legacy
    if sdk_candidates:
        return sorted(sdk_candidates, key=lambda p: _version_sort_key(p.name), reverse=True)[0]
    if env_candidates:
        return env_candidates[0]
    return sdk_ndk_root / ndk_version


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('apk', type=Path)
    parser.add_argument('--tools-root', type=Path, default=Path(__file__).resolve().parents[2] / 'build-tools')
    parser.add_argument('--native-dir', type=Path, help='optional build tree: compare packaged libraries to built files')
    parser.add_argument('--expected-package', help='expected application ID; defaults to the source manifest package')
    parser.add_argument('--aapt', type=Path, help='path to the Android SDK aapt executable')
    parser.add_argument('--readelf', type=Path, help='path to the NDK llvm-readelf executable')
    parser.add_argument('--require-whip', action='store_true')
    parser.add_argument('--require-nondebuggable', action='store_true')
    args = parser.parse_args()
    versions = load_toolchain_versions()
    build_tools = versions.get('BUILD_TOOLS_VERSION', '36.0.0')
    ndk_version = versions.get('NDK_VERSION', 'r30')
    sdk = default_sdk_dir(args.tools_root, build_tools) / 'build-tools' / build_tools
    exe = '.exe' if os.name == 'nt' else ''
    host_tag = 'windows-x86_64' if os.name == 'nt' else 'linux-x86_64'
    aapt = args.aapt or sdk / f'aapt{exe}'
    readelf = args.readelf or default_ndk_dir(args.tools_root, ndk_version, build_tools) / 'toolchains' / 'llvm' / 'prebuilt' / host_tag / 'bin' / f'llvm-readelf{exe}'
    errors = []
    try:
        print('APK SHA-256:', hashlib.sha256(args.apk.read_bytes()).hexdigest())
        badging = run_tool([aapt, 'dump', 'badging', args.apk])
        if args.require_nondebuggable and re.search(r'^application-debuggable\b', badging, re.MULTILINE):
            errors.append('APK sets android:debuggable=true')
        package = re.search(r"package: name='([^']+)' versionCode='([^']+)' versionName='([^']*)'", badging)
        android_source = Path(__file__).resolve().parents[1] / 'obs-studio/frontend/cmake/android'
        manifest = ET.parse(android_source / 'AndroidManifest.xml').getroot()
        android = '{http://schemas.android.com/apk/res/android}'
        expected_package = (args.expected_package or manifest.get('package'), manifest.get(android + 'versionCode'),
                            manifest.get(android + 'versionName'))
        if not package or package.groups() != expected_package:
            errors.append(f'package name/version differs from source manifest: {expected_package}')
        for label, expected in [('sdkVersion', '29'), ('targetSdkVersion', '35')]:
            if not re.search(r"^" + label + r":'" + expected + r"'$", badging, re.MULTILINE):
                errors.append(f'{label} is not {expected}')
        if "application-icon-" not in badging:
            errors.append('missing application launcher icon')
        missing_locales = missing_notification_locales(aapt, args.apk, android_source)
        if missing_locales:
            errors.append('missing foreground notification translations: ' + ', '.join(sorted(missing_locales)))
        for permission in sorted(PERMISSIONS):
            if f"uses-permission: name='{permission}'" not in badging:
                errors.append('missing permission ' + permission)
        with ZipFile(args.apk) as apk, tempfile.TemporaryDirectory(prefix='obs-apk-check-') as tmp:
            names = apk.namelist()
            if args.require_whip and 'assets/obs-plugins/obs-webrtc.so' not in names:
                errors.append('missing bundled WHIP plugin (obs-webrtc.so)')
            if len(names) != len(set(names)):
                errors.append('APK contains duplicate ZIP entry names')
            dex = [apk.read(n) for n in names if re.fullmatch(r'classes\d*\.dex', n)]
            for name in CLASSES:
                if not any(name in item for item in dex):
                    errors.append('missing Java class ' + name.decode())
            for sym in QUICK_CONTROL_DEX_SYMBOLS:
                if not any(sym in item for item in dex):
                    errors.append('missing quick-control Java/JNI symbol ' + sym.decode())
            errors.extend(check_quick_action_contract(Path(__file__).resolve().parents[1]))
            if not any(b'onCapturedContentResize' in item for item in dex):
                errors.append('missing captured-content resize callback')
            libs = [n for n in names if (n.startswith('lib/arm64-v8a/') or n.startswith('assets/obs-plugins/')) and n.endswith('.so')]
            if not libs:
                errors.append('no arm64-v8a native libraries')
            for path in libs:
                payload = apk.read(path)
                short = path.rsplit('/', 1)[-1]
                if b'obsproject.com/logs/upload' in payload:
                    errors.append(path + ' includes the OBS log upload endpoint')
                if short == 'libobs_arm64-v8a.so' and any(marker not in payload for marker in
                        (b'Basic.MainMenu.Help.Logs.ExportCurrentLog', b'Basic.MainMenu.Help.Logs.ExportLastLog')):
                    errors.append('Android current or previous log export is missing from APK')
                if short == 'obs-ffmpeg.so':
                    if b'Select a specific Android MediaCodec component' in payload:
                        errors.append('obs-ffmpeg.so contains the obsolete FFmpeg codec_name patch; rebuild FFmpeg')
                    if b'Output buffer width=%d height=%d stride=%d slice-height=%d' not in payload:
                        errors.append('FFmpeg MediaCodec crop and layout patch missing from APK')
                    if b'No hardware-accelerated MediaCodec video decoder found' not in payload:
                        errors.append('FFmpeg strict hardware decoder selection missing from APK')
                    if b'Display dimensions %dx%d exceed storage %dx%d' not in payload:
                        errors.append('FFmpeg libaom AV1 software decoder missing from APK')
                    if b'FFmpeg MediaCodec Java VM registered' not in payload:
                        errors.append('FFmpeg MediaCodec Java VM registration missing from APK')
                if short == 'android-screen.so' and b'alpha_mode' in payload:
                    errors.append('android-screen.so contains the obsolete Alpha mode setting')
                if short == 'android-mediacodec.so' and (b'dropped_load=' not in payload or b'event=bitrate-update-rejected' not in payload):
                    errors.append('MediaCodec stability/bitrate recovery code missing from APK')
                if short == 'android-capture.so' and b'yuv_low_latency' not in payload:
                    errors.append('UVC YUV low-latency mode missing from APK')
                if short == 'android-capture.so' and b'event=acquire_stopped' not in payload:
                    errors.append('UVC transport recovery diagnostics missing from APK')
                if short == 'android-capture.so' and b'low_latency_unbuffered' not in payload and b'yuv_unbuffered' not in payload:
                    errors.append('UVC independent cadence/buffering control missing from APK')
                if short == 'android-capture.so' and b'transport=iso' not in payload:
                    errors.append('UVC Isochronous support missing from APK')
                if short == 'android-capture.so' and any(marker not in payload for marker in
                        (b'event=cadence_input', b'event=cadence_pts', b'event=probe_clock')):
                    errors.append('UVC input cadence diagnostics missing from APK')
                if short == 'liblibobs.so' and b'event=cadence_select' not in payload:
                    errors.append('OBS UVC frame-selection diagnostics missing from APK')
                if short == 'liblibobs.so' and b'Cannot open Android image document' not in payload:
                    errors.append('Android image document I/O missing from APK')
                if short == 'obs-ffmpeg.so' and b'ffmpeg_x265' not in payload:
                    errors.append('OBS software HEVC encoder missing from APK')
                if short in ('liblibobs.so', 'obs-ffmpeg.so') and any(marker not in payload for marker in
                        (b'libx265 H.265 / HEVC', b'libaom AV1')):
                    errors.append(short + ' lacks compiled FFmpeg x265/AOM encoders')
                digest = hashlib.sha256(payload).hexdigest()
                print(f'{path} SHA-256 {digest}')
                if not check_elf_header(payload):
                    errors.append(path + ' is not little-endian AArch64 ELF64')
                if args.native_dir:
                    # Qt/runtime binaries and optional prebuilt libndi.so come from SDKs.
                    # Project binaries must match a fresh compiler output, never a packaging cache.
                    external = short.startswith(('libQt', 'libplugins_')) or short in ('libc++_shared.so', 'libndi.so')
                    if not external:
                        candidates = [p for p in args.native_dir.rglob(short) if p.is_file()
                                      and not any(part in ('android-build', 'android-package-source', 'rundir')
                                                  for part in p.relative_to(args.native_dir).parts)]
                        if not candidates:
                            errors.append(path + ' has no authoritative compiler output')
                        else:
                            strip = readelf.with_name('llvm-strip' + readelf.suffix)
                            matched = False
                            for index, candidate in enumerate(candidates):
                                if hashlib.sha256(candidate.read_bytes()).hexdigest() == digest:
                                    matched = True
                                    break
                                normalized = Path(tmp) / f'current-{index}-{short}'
                                run_tool([strip, '--strip-unneeded', '-o', normalized, candidate])
                                if hashlib.sha256(normalized.read_bytes()).hexdigest() == digest:
                                    matched = True
                                    break
                            if not matched:
                                errors.append(path + ' differs from authoritative compiler output (including fresh strip)')
                if path.startswith('assets/obs-plugins/'):
                    temp_plug = Path(tmp) / f'plug-{short}'
                    temp_plug.write_bytes(payload)
                    dyn_out = run_tool([readelf, '-d', temp_plug])
                    needed = re.findall(r'\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]', dyn_out)
                    ndk_system = {
                        'libc.so', 'libm.so', 'libdl.so', 'liblog.so', 'libz.so', 'libandroid.so',
                        'libEGL.so', 'libGLESv2.so', 'libGLESv3.so', 'libmediandk.so', 'libcamera2ndk.so',
                        'libaaudio.so', 'libOpenSLES.so', 'libjnigraphics.so', 'libnativewindow.so',
                    }
                    for dep in needed:
                        if dep not in ndk_system and f'lib/arm64-v8a/{dep}' not in names:
                            errors.append(f'{path} requires {dep}, which is missing from lib/arm64-v8a/')
                if short not in REQUIRED:
                    continue
                temp = Path(tmp) / short
                temp.write_bytes(payload)
                symbols, undefined = dynamic_symbols(run_tool([readelf, '--dyn-syms', '--wide', temp]))
                missing = REQUIRED[short] - symbols
                if missing:
                    errors.append(f'{short} missing exported symbols: {", ".join(sorted(missing))}')
                missing_imports = IMPORTED.get(short, set()) - undefined
                if missing_imports:
                    errors.append(f'{short} missing expected dynamic imports: {", ".join(sorted(missing_imports))}')
            for name in REQUIRED:
                if f'lib/arm64-v8a/{name}' not in names and f'assets/obs-plugins/{name}' not in names:
                    errors.append('missing arm64 library ' + name)
    except (OSError, ET.ParseError, BadZipFile, subprocess.CalledProcessError) as exc:
        print('FAIL: cannot inspect APK:', exc, file=sys.stderr)
        return 2
    for error in errors:
        print('FAIL:', error)
    if not errors:
        print('PASS: APK structure, metadata, native architecture and symbols checked.')
    print('This is not a runtime, hardware-encoding, streaming or security test.')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
