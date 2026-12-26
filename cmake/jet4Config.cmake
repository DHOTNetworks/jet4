# jet4 package config
include(CMakeFindDependencyMacro)
# no external deps
add_library(jet4::jet4 UNKNOWN IMPORTED)
# placeholder; real install would set imported location
