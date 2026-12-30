cmake_minimum_required(VERSION 3.16)

set(PROJECT_VER "ag-codex-remote-1.4.2")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ag-codex-remote)

include("${CMAKE_CURRENT_LIST_DIR}/esp_lvgl_adapter_fix.cmake")
