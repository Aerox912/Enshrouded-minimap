#pragma once
#include "shroudforge_mod_native.h"
#include <cstddef>
#include <cstring>

inline bool supports_lifecycle(const ShroudforgeModHost* host, const char* owner) noexcept {
    return host && host->abi_version >= 3 &&
        host->size >= offsetof(ShroudforgeModHost, register_lifecycle) + sizeof(host->register_lifecycle) &&
        host->mod_id && std::strcmp(host->mod_id, owner) == 0 && host->register_lifecycle;
}
