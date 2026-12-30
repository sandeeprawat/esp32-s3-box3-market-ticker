cmake_minimum_required(VERSION 3.16)
# Machine-specific settings such as the relay URL go in sdkconfig.local, which is not committed.
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.local")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(box_market_demo)
