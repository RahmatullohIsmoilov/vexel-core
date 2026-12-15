// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-base: ABI version queries and error strings.

#include "vexel/base.h"

#include <cstdint>

namespace {

#define VX_STR_IMPL(x) #x
#define VX_STR(x) VX_STR_IMPL(x)

constexpr const char kVersionString[] = VX_STR(VX_API_VERSION_MAJOR_VALUE) "." VX_STR(
    VX_API_VERSION_MINOR_VALUE) "." VX_STR(VX_API_VERSION_PATCH_VALUE);

#undef VX_STR
#undef VX_STR_IMPL

} // namespace

extern "C" {

uint32_t vx_api_version(void) { return VX_API_VERSION; }

const char *vx_api_version_string(void) { return kVersionString; }

bool vx_api_version_compatible(uint32_t header_version) {
    const uint32_t runtime = VX_API_VERSION;
    return VX_VERSION_MAJOR(header_version) == VX_VERSION_MAJOR(runtime) &&
           VX_VERSION_MINOR(header_version) <= VX_VERSION_MINOR(runtime);
}

const char *vx_result_string(vx_result result) {
    switch (result) {
    case VX_OK:
        return "success";
    case VX_ERROR_UNKNOWN:
        return "unknown error";
    case VX_ERROR_INVALID_ARGUMENT:
        return "invalid argument";
    case VX_ERROR_OUT_OF_MEMORY:
        return "out of memory";
    case VX_ERROR_NOT_IMPLEMENTED:
        return "not implemented";
    case VX_ERROR_UNSUPPORTED:
        return "unsupported";
    case VX_ERROR_PLATFORM:
        return "platform error";
    case VX_ERROR_ABI_MISMATCH:
        return "ABI version mismatch";
    case VX_ERROR_ALREADY_EXISTS:
        return "already exists";
    case VX_ERROR_NOT_FOUND:
        return "not found";
    case VX_ERROR_INVALID_STATE:
        return "invalid state";
    case VX_ERROR_LIMIT_REACHED:
        return "limit reached";
    case VX_ERROR_CANCELLED:
        return "cancelled";
    default:
        return "unrecognized result code";
    }
}

} // extern "C"
