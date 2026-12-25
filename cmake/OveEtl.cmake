# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.
#
# ETL (Embedded Template Library) — header-only fixed-capacity STL-like
# containers (vector, string, map, list, deque, …) for C++ apps.
#
# ETL is header-only and always usable in both heap and zeroheap modes:
# every non-intrusive container is fixed-capacity, so the heap is never
# touched.  Configured to integrate cleanly with oveRTOS's
# `-fno-exceptions -fno-rtti` C++ defaults: ETL_NO_EXCEPTIONS routes
# capacity overflow / out-of-range / illegal-state through ETL's
# error-handler hook instead of `throw`, matching the rest of the
# binding's "errors are values" posture.
#
# Public function:
#
#   ove_use_etl([TARGET <target>])
#       Adds the ETL include directory and CXX-scoped ETL_NO_EXCEPTIONS
#       define — on <target> (PRIVATE) when TARGET is given, or at
#       directory scope when omitted.  No-op if ETL is not vendored
#       under ${OVE_DL_DIR}/etl/include (e.g. C-only builds).
#
# Apps and bindings consume ETL via `#include <etl/vector.h>` etc.;
# nothing else is required.

if(_OVE_ETL_INCLUDED)
    return()
endif()
set(_OVE_ETL_INCLUDED TRUE)

function(ove_use_etl)
    cmake_parse_arguments(_OVE_ETL "" "TARGET" "" ${ARGN})
    if(_OVE_ETL_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR
            "ove_use_etl: unexpected arguments: ${_OVE_ETL_UNPARSED_ARGUMENTS}")
    endif()

    set(_etl_include "${OVE_DL_DIR}/etl/include")

    if(DEFINED OVE_DL_DIR AND EXISTS "${_etl_include}/etl/vector.h")
        # Match oveRTOS's `-fno-exceptions -fno-rtti` defaults: ETL routes
        # capacity-full / out-of-range / illegal-state through a global
        # error-handler hook instead of throwing.  Without this define ETL
        # falls back to `throw etl::*_exception(...)`, which fails to link
        # under `-fno-exceptions`.
        if(_OVE_ETL_TARGET)
            target_include_directories(${_OVE_ETL_TARGET} PRIVATE ${_etl_include})
            target_compile_definitions(${_OVE_ETL_TARGET} PRIVATE
                $<$<COMPILE_LANGUAGE:CXX>:ETL_NO_EXCEPTIONS>)
        else()
            include_directories(${_etl_include})
            add_compile_definitions($<$<COMPILE_LANGUAGE:CXX>:ETL_NO_EXCEPTIONS>)
        endif()

        message(STATUS "  ETL: ${_etl_include}")
    else()
        message(STATUS
            "  ETL: not vendored at ${_etl_include} "
            "(run 'ove download' if your app uses ETL containers)")
    endif()
endfunction()
