//
// Created by Z on 12/04/2026.
//

#include "precision_policy.h"

namespace ocarina {

namespace {

StoragePrecisionPolicy &global_storage_policy_impl() noexcept {
    static StoragePrecisionPolicy policy{
        .policy = PrecisionPolicy::force_f32,
        .allow_real_in_storage = true};
    return policy;
}

}// namespace

void set_global_storage_policy(StoragePrecisionPolicy policy) noexcept {
    global_storage_policy_impl() = policy;
}

StoragePrecisionPolicy global_storage_policy() noexcept {
    return global_storage_policy_impl();
}

}// namespace ocarina