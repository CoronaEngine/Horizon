#include <Horizon.h>
#include <horizon/core/logging.h>

#include <iostream>

int main()
{
    horizon::core::set_log_level(horizon::core::LogLevel::Info);
    ktm::fvec3 value(1.0f, 2.0f, 3.0f);
    std::cout << "horizon-package-ok " << value.x << "\n";
    return 0;
}
