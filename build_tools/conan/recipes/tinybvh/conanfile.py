from conan import ConanFile
from conan.tools.files import copy, download


class TinyBVHConan(ConanFile):
    name = "tinybvh"
    version = "1.9.2"
    package_type = "header-library"
    license = "MIT"
    homepage = "https://github.com/jbikker/tinybvh"
    description = "BVH construction and software GPU traversal layouts"
    no_copy_source = True
    _revision = "58439efd892f6738f7ffc4e7fcf3cd50ecb9a3b2"

    def source(self):
        # Fetch only library headers, avoiding the repository's benchmark assets.
        for name in ("tiny_bvh.h", "tiny_bvh_base.h", "tiny_bvh_x86_float.h",
                     "tiny_bvh_x86_double.h", "tiny_bvh_arm_float.h",
                     "tiny_bvh_arm_double.h", "LICENSE"):
            download(self, f"https://raw.githubusercontent.com/jbikker/tinybvh/{self._revision}/{name}", name)

    def package(self):
        copy(self, "*.h", src=self.source_folder, dst=f"{self.package_folder}/include")
        copy(self, "LICENSE", src=self.source_folder, dst=f"{self.package_folder}/licenses")

    def package_info(self):
        self.cpp_info.bindirs = []
        self.cpp_info.libdirs = []
        self.cpp_info.set_property("cmake_file_name", "tinybvh")
        self.cpp_info.set_property("cmake_target_name", "tinybvh::tinybvh")
