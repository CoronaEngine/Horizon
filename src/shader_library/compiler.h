#pragma once

#include "reflection.h"

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace ocarina::shader_library
{

struct CompiledLibrary
{
    Library declarations;
    std::string build_tag;
    std::vector<unsigned char> ir;
    std::set<std::filesystem::path> dependencies;
};

CompiledLibrary compile_library(const std::filesystem::path &input, const std::string &include_name,
                                const std::string &alias);

struct CompiledStage
{
    std::vector<std::uint32_t> words;
    std::set<std::filesystem::path> dependencies;
};

CompiledStage compile_stage(const std::filesystem::path &input, const std::string &stage, const std::string &entry);

}  // namespace ocarina::shader_library
