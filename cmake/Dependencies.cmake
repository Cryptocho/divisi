# Resolve only system-installed packages; configuration never downloads sources.
find_package(nlohmann_json 3.11 CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(PipeWire REQUIRED IMPORTED_TARGET libpipewire-0.3>=0.3.65)
pkg_check_modules(SndFile REQUIRED IMPORTED_TARGET sndfile>=1.0.28)

if(BUILD_TESTING)
    find_package(doctest 2.4 CONFIG REQUIRED)
endif()
