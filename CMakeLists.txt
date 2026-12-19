cmake_minimum_required(VERSION 3.16.0)
# версія — одна, з src/app.h (FW_VERSION): її ж бачить завантажувач і журнал запуску
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/src/app.h" _fw REGEX "^#define FW_VERSION ")
string(REGEX REPLACE ".*\"([^\"]+)\".*" "\\1" PROJECT_VER "${_fw}")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32cam-ipcam)
