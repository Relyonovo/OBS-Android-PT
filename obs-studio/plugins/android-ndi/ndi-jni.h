/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ndi_jni_peer {
	char name[160];
	char address[96];
};

bool ndi_jni_acquire_discovery(void);
void ndi_jni_release_discovery(void);
int ndi_jni_enum_peers(struct ndi_jni_peer *out, int max);
bool ndi_jni_native_lib_dir(char *out, size_t size);

#ifdef __cplusplus
}
#endif
