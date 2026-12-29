# SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
#
# SPDX-License-Identifier: CC0-1.0

# Used if Visual Studio doesn't come with a script to enable the segment heap
# (e.g. the build tools without the CMake component). It's added to the sources
# of the executable, so CMake merges it with the default manifest.
set(CHATTERINO_SEGMENT_HEAP_MANIFEST "${CMAKE_CURRENT_LIST_DIR}/SegmentHeap.manifest")

if(NOT DEFINED ENV{VSINSTALLDIR})
    message(STATUS "Missing VSINSTALLDIR environment variable - enabling segment heap with our manifest.")
    return()
endif()

set(segment_heap_path "$ENV{VSINSTALLDIR}Common7/IDE/CommonExtensions/Microsoft/CMake/cmake/Microsoft/SegmentHeap.cmake")
if (NOT EXISTS "${segment_heap_path}")
    message(STATUS "Missing '${segment_heap_path}'. Enabling segment heap with our manifest.")
    return()
endif()

message(STATUS "Including segment heap script from '${segment_heap_path}'.")
unset(CHATTERINO_SEGMENT_HEAP_MANIFEST)
include("${segment_heap_path}")
