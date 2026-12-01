cmake_minimum_required(VERSION 3.25)
# Extracts the whole disc (about 7 GB) to Disc/DATA (or -DGAME=<folder>), for building from and playing a folder.
# Not needed to build: build.cmake -DDISC=<image> builds from the image itself.
if(NOT DEFINED DISC OR NOT EXISTS "${DISC}")
    message(FATAL_ERROR "Usage: cmake -DDISC=/path/to/brawl.iso -P extract.cmake")
endif()
set(EXTRACT "${DISC}")
include("${CMAKE_CURRENT_LIST_DIR}/build.cmake")
