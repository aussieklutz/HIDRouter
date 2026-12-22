cmake_minimum_required(VERSION 3.16)
# Explicit version: no git describe, so builds work from any checkout state.
# Release builds set HIDRTR_VERSION (.github/workflows/release.yml).
if(DEFINED ENV{HIDRTR_VERSION})
    set(PROJECT_VER "$ENV{HIDRTR_VERSION}")
else()
    set(PROJECT_VER "3.0.0-dev")
endif()
# router_core supplies the receiver-side link logic; common holds the radio
# and crypto glue shared with the router.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../router/components" "${CMAKE_CURRENT_LIST_DIR}/../common/components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(hid_router_receiver)
