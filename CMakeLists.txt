cmake_minimum_required(VERSION 3.21)
project(TWD_FMOD_Logger LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(fmod_logger SHARED src/logger_dll.cpp)
target_compile_definitions(fmod_logger PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
set_target_properties(fmod_logger PROPERTIES OUTPUT_NAME "fmod_logger" PREFIX "")

add_executable(injector src/injector.cpp)
target_compile_definitions(injector PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
set_target_properties(injector PROPERTIES OUTPUT_NAME "injector")
