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
pkg_check_modules(PipeWire REQUIRED IMPORTED_TARGET libpipewire-0.3>=0.3.65)
pkg_check_modules(SndFile REQUIRED IMPORTED_TARGET sndfile>=1.0.28)
pkg_check_modules(PangoCairo REQUIRED IMPORTED_TARGET pangocairo>=1.40)
find_path(DIVISI_POCKETFFT_INCLUDE_DIR NAMES pocketfft_hdronly.h
    DOC "System include directory for pocketfft_hdronly.h" REQUIRED)

if(BUILD_TESTING)
    find_package(doctest 2.4 CONFIG REQUIRED)
endif()
