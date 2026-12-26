#include "ast/function.h"
#include "core/type_system/precision_policy.h"
#include "core/type_system/type_desc.h"
#include "math/real.h"

#include <cstdlib>
#include <iostream>

using namespace ocarina;

int main() {
    // The same kernel may be built under different storage policies in one process.
    // A later policy change must not alter an existing kernel's parameter ABI.
    const auto build = [](PrecisionPolicy policy) {
        set_global_storage_policy({.policy = policy, .allow_real_in_storage = true});
        return Function::define_kernel([] {
            (void)Function::current()->argument(Type::of<real>());
            (void)Function::current()->argument(Type::of<float>());
        });
    };

    const auto previous = global_storage_policy();
    const auto narrow = build(PrecisionPolicy::force_f16);
    const auto wide = build(PrecisionPolicy::force_f32);
    const auto narrow_again = build(PrecisionPolicy::force_f16);
    set_global_storage_policy(previous);

    const auto matches = [](const Function &kernel, PrecisionPolicy policy, const Type *real_type) {
        const auto args = kernel.arguments();
        return kernel.storage_policy().policy == policy && args.size() == 2u &&
               args[0].type() == real_type && args[1].type() == Type::of<float>();
    };
    if (!matches(*narrow, PrecisionPolicy::force_f16, Type::of<half>()) ||
        !matches(*wide, PrecisionPolicy::force_f32, Type::of<float>()) ||
        !matches(*narrow_again, PrecisionPolicy::force_f16, Type::of<half>())) {
        std::cerr << "Kernel arguments did not retain their explicit storage precision\n";
        return EXIT_FAILURE;
    }
    if (narrow->hash() == wide->hash() || narrow->hash() != narrow_again->hash()) {
        std::cerr << "Kernel identity must distinguish and reuse matching storage layouts\n";
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
