cmake_minimum_required(VERSION 3.16)
project(ff9_asset_importer LANGUAGES C)

if(NOT WIN32)
    message(FATAL_ERROR "ff9_asset_importer requires a Windows target toolchain.")
endif()

add_executable(ff9_asset_importer tools/ff9_asset_importer.c tools/third_party/LzmaDec.c)
target_include_directories(ff9_asset_importer SYSTEM PRIVATE tools/third_party)
target_compile_features(ff9_asset_importer PRIVATE c_std_11)

if(MSVC)
    target_compile_options(ff9_asset_importer PRIVATE /W4)
elseif(MINGW)
    target_compile_options(ff9_asset_importer PRIVATE -Wall -Wextra)
    target_link_options(ff9_asset_importer PRIVATE -municode)
endif()
