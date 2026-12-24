cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Shown in the status. Without it ESP-IDF asks git, but only when CMake runs, so a
# build after an update would keep the old number. The same as in receiver/pyproject.toml.
set(PROJECT_VER "0.11.0")
project(cold_storage_monitor)
