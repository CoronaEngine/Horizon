#pragma once

#include "reflection.h"

#include <span>
#include <string>

namespace ocarina::shader_library
{

std::string generate_wrapper(const Library &lib, const std::string &input_filename);
std::string generate_header(const Library &lib);
std::string generate_cpp(const Library &lib, const std::string &header_path, const std::string &build_tag,
                         std::span<const unsigned char> ir);

}  // namespace ocarina::shader_library
