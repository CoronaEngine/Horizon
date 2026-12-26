cmake_minimum_required(VERSION 4.0)

if(NOT EXISTS "${TOOL}" OR NOT IS_ABSOLUTE "${WORK}")
    message(FATAL_ERROR "Specify -DTOOL=<generator> and -DWORK=<absolute test directory>")
endif()
string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef id)
set(dir "${WORK}/${id}")
file(MAKE_DIRECTORY "${dir}/detail")

function(generate name)
    set(path "${dir}/${name}")
    execute_process(
        COMMAND "${TOOL}" --input "${path}" --output "${path}.hpp"
            --source "${path}.cpp" --include-name "${name}" --depfile "${path}.d"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 30)
    if(ARGC EQUAL 2)
        string(FIND "${output}\n${error}" "${ARGV1}" position)
        if(NOT result MATCHES "^[1-9][0-9]*$" OR position LESS 0)
            message(FATAL_ERROR "${name} should fail with '${ARGV1}', got ${result}\n${output}\n${error}")
        endif()
    elseif(NOT result STREQUAL "0" OR NOT EXISTS "${path}.hpp"
            OR NOT EXISTS "${path}.cpp" OR NOT EXISTS "${path}.d")
        message(FATAL_ERROR "Failed to generate ${name}, result=${result}\n${output}\n${error}")
    endif()
endfunction()

# Only the nested include changes. Both the module name and root source stay fixed.
file(WRITE "${dir}/scale.slang" [=[
#include "detail/constants.slang"
uint scaleValue(uint value) { return value * LIBRARY_FACTOR; }
]=])
file(WRITE "${dir}/detail/constants.slang" "#include \"factor.slang\"\n")
file(WRITE "${dir}/detail/factor.slang" "#define LIBRARY_FACTOR 2u\n")
generate(scale.slang)
file(READ "${dir}/scale.slang.d" deps)
if(NOT deps MATCHES "scale[.]slang[.]hpp:")
    message(FATAL_ERROR "The depfile must target the generated header\n${deps}")
endif()
string(REGEX REPLACE "^.*scale[.]slang[.]hpp:" "" prerequisites "${deps}")
foreach(file IN ITEMS scale.slang constants.slang factor.slang)
    string(FIND "${prerequisites}" "${file}" position)
    if(position LESS 0)
        message(FATAL_ERROR "Missing dependency ${file}\n${deps}")
    endif()
endforeach()
file(SHA256 "${dir}/scale.slang.cpp" before)
file(WRITE "${dir}/detail/factor.slang" "#define LIBRARY_FACTOR 3u\n")
generate(scale.slang)
file(SHA256 "${dir}/scale.slang.cpp" after)
if(before STREQUAL after)
    message(FATAL_ERROR "Changing a transitive include did not change the embedded module")
endif()

file(WRITE "${dir}/reserved.slang" "float main(float x) { return x; }\n")
generate(reserved.slang "main is not allowed")
file(WRITE "${dir}/entry.glsl" "#version 450\nvoid main() {}\n")
generate(entry.glsl "main is not allowed")
file(WRITE "${dir}/detail/entry.hlsli" [=[
[shader("fragment")]
float4 shade() : SV_Target { return float4(1, 0, 0, 1); }
]=])
file(WRITE "${dir}/entry.hlsl" "#include \"detail/entry.hlsli\"\nfloat helper(float x) { return x; }\n")
generate(entry.hlsl "entry points are not allowed")
file(WRITE "${dir}/entry.slang" [=[
[shader("compute")]
[numthreads(1, 1, 1)]
void launch() {}
]=])
generate(entry.slang "entry points are not allowed")
file(WRITE "${dir}/detail/resource.slang" "StructuredBuffer<float> hidden;\n")
file(WRITE "${dir}/resource.slang" [=[
#include "detail/resource.slang"
float lookup(uint i) { return hidden[i]; }
]=])
generate(resource.slang "global shader parameters and resources are not allowed")
file(WRITE "${dir}/static.slang" [=[
struct Data { float value; static StructuredBuffer<float> hidden; };
float lookup(uint i) { return Data::hidden[i]; }
]=])
generate(static.slang "only non-static data fields are supported")
file(WRITE "${dir}/keyword.slang" "float class(float x) { return x; }\n")
generate(keyword.slang "invalid C++ identifier")
file(WRITE "${dir}/external.slang" "extern static const float x; float readX() { return x; }\n")
generate(external.slang "extern declarations are not supported")
file(WRITE "${dir}/wave.slang" "float fold(float x) { return WaveActiveSum(x); }\n")
generate(wave.slang "spvGroupNonUniformArithmetic")
file(WRITE "${dir}/output.slang" "void fill(out float x) { x = 1.0; }\n")
generate(output.slang "out/inout arguments are not supported")
file(WRITE "${dir}/mutation.slang" "void update(inout float x) { x += 1.0; }\n")
generate(mutation.slang "out/inout arguments are not supported")

execute_process(
    COMMAND "${RUNTIME_TEST}" --implicit-resource
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 30)
if(result STREQUAL "0" OR NOT "${output}\n${error}" MATCHES "cannot introduce implicit descriptor heaps")
    message(FATAL_ERROR "Expected rejection of the implicit descriptor heap, got ${result}\n${output}\n${error}")
endif()

file(REMOVE_RECURSE "${dir}")
