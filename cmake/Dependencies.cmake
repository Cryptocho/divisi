# Resolve only system-installed packages; configuration never downloads sources.
find_package(nlohmann_json 3.11 CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(SQLite3 3.35 REQUIRED)
# CMake 4.3 renamed the imported target; retain support for the 3.25 minimum.
if(TARGET SQLite3::SQLite3)
    set(divisi_sqlite_target SQLite3::SQLite3)
else()
    set(divisi_sqlite_target SQLite::SQLite3)
endif()
find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)
find_package(LibArchive REQUIRED)
pkg_check_modules(PipeWire REQUIRED IMPORTED_TARGET libpipewire-0.3>=0.3.65)

# The native MIDI adapter needs SPA UMP, not only the PipeWire audio ABI.
include(CMakePushCheckState)
include(CheckCXXSourceCompiles)
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_LIBRARIES PkgConfig::PipeWire)
check_cxx_source_compiles([=[
    #include <pipewire/pipewire.h>
    #include <spa/control/control.h>
    #include <spa/control/ump-utils.h>
    int main() {
        static_assert(SPA_CONTROL_UMP != SPA_CONTROL_Midi);
        return spa_ump_message_size(0u) == 0u;
    }
]=] DIVISI_PIPEWIRE_HAS_SPA_UMP)
cmake_pop_check_state()
if(NOT DIVISI_PIPEWIRE_HAS_SPA_UMP)
    message(FATAL_ERROR
        "PipeWire ${PipeWire_VERSION} lacks the SPA UMP MIDI API needed by Divisi. "
        "Install PipeWire/SPA development files that provide spa/control/ump-utils.h "
        "and SPA_CONTROL_UMP, then reconfigure with cmake --fresh.")
endif()

pkg_check_modules(SndFile REQUIRED IMPORTED_TARGET sndfile>=1.0.28)
pkg_check_modules(Cairo REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(PangoCairo REQUIRED IMPORTED_TARGET pangocairo>=1.40)
pkg_check_modules(Zstd REQUIRED IMPORTED_TARGET libzstd)
find_path(DIVISI_POCKETFFT_INCLUDE_DIR NAMES pocketfft_hdronly.h
    DOC "System include directory for pocketfft_hdronly.h" REQUIRED)

if(BUILD_TESTING)
    find_package(doctest 2.4 CONFIG REQUIRED)
endif()
