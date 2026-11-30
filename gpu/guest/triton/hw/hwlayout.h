/* The layouts the user-mode drivers (ARM64X and i686) and the kernel driver must agree on, pinned. Every struct
 * here crosses from a user-mode driver to hwtriton.sys as escape data or allocation private data, and a 32-bit
 * program's buffer reaches the 64-bit kernel byte for byte (WOW64 does not translate it). A size or offset that
 * moves fails the build. Include after viogpum.h and hwescape.h. */
#pragma once
#include <stddef.h>

static_assert(sizeof(VIOGPU_ESCAPE) == 108, "VIOGPU_ESCAPE");
static_assert(sizeof(VIOGPU_ADAPTERINFO) == 32, "VIOGPU_ADAPTERINFO");
static_assert(offsetof(VIOGPU_ADAPTERINFO, AdapterLuid) == 24, "VIOGPU_ADAPTERINFO.AdapterLuid");
static_assert(sizeof(VIOGPU_RESOURCE_SHARED_TEXTURE_OPTIONS) == 192, "VIOGPU_RESOURCE_SHARED_TEXTURE_OPTIONS");
static_assert(sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE) == 204, "VIOGPU_CREATE_ALLOCATION_EXCHANGE");
static_assert(sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX) == 212, "VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX");
static_assert(offsetof(VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX, LookupCookie) == 204, "LookupCookie");
static_assert(sizeof(struct hw_escape) == 36, "hw_escape");
static_assert(offsetof(struct hw_escape, user) == 28, "hw_escape.user");
static_assert(sizeof(struct hw_blt_escape) == 48, "hw_blt_escape");
static_assert(offsetof(struct hw_blt_escape, offset) == 40, "hw_blt_escape.offset");
static_assert(sizeof(struct hw_capset) == 24, "hw_capset");
