# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.
#
# OveLinuxFixtures.cmake — generate the Linux-personality guest fixtures at
# build time, so the large byte-array headers are NOT committed to git. The
# rootfs is the one `ove build` stages at <workspace>/build/rootfs.cpio; if it
# is missing the build FAILS with an actionable message.

if(COMMAND ove_linux_generate_fixtures)
    return()
endif()

# ove_linux_generate_fixtures(<out-dir-var> FIXTURES <names...>)
#   Generates loader_<name>_image.h headers into <build>/ove_linux_fixtures and
#   returns that directory in <out-dir-var>. Supported names:
#     rootfs — embed <workspace>/build/rootfs.cpio (SYM ove_test_rootfs_cpio)
#   FATAL_ERROR if a required artifact is missing.
function(ove_linux_generate_fixtures out_var)
    cmake_parse_arguments(F "" "" "FIXTURES" ${ARGN})
    if(NOT DEFINED OVE_DIR)
        message(FATAL_ERROR "ove_linux_generate_fixtures: OVE_DIR is not set")
    endif()
    if(NOT DEFINED OVE_GEN_DIR)
        message(FATAL_ERROR "ove_linux_generate_fixtures: OVE_GEN_DIR is not set")
    endif()
    set(gendir "${CMAKE_BINARY_DIR}/ove_linux_fixtures")
    file(MAKE_DIRECTORY "${gendir}")
    set(embed "${OVE_DIR}/tests/cmake/embed_bin.cmake")

    foreach(fx ${F_FIXTURES})
        if(fx STREQUAL "rootfs")
            # OVE_GEN_DIR is <workspace>/generated; build/ lives alongside it.
            get_filename_component(cpio "${OVE_GEN_DIR}/../build/rootfs.cpio" ABSOLUTE)
            # Re-run CMake configure (and thus re-embed) whenever the cpio changes,
            # so a Buildroot rootfs rebuild is picked up by `ove build` alone.
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${cpio}")
            if(NOT EXISTS "${cpio}")
                message(FATAL_ERROR
                    "Linux-personality fixture: ${cpio} not found.\n"
                    "  'ove build' links the rootfs there from OVE_LINUX_ROOTFS, else from the\n"
                    "  configured Buildroot output: build Buildroot or set OVE_LINUX_ROOTFS.")
            endif()
            # Zephyr runs the program UNPRIVILEGED: place the cpio in an executable .text
            # subsection so its user threads can execute libc.so's RO text IN-PLACE from the
            # embedded cpio (the kernel's user-RX .text MPU region already covers .text — no
            # separate partition, so no MPU-budget overflow). The FreeRTOS and NuttX seams give
            # their unprivileged guests an executable MPU view of the default fixture window, so
            # those engines keep the default section.
            set(_extra_args)
            if(OVE_RTOS STREQUAL "zephyr")
                set(_extra_args "-DSECTION=.text.ove_rootfs")
            endif()
            execute_process(
                COMMAND ${CMAKE_COMMAND} -DIN=${cpio}
                        -DOUT=${gendir}/loader_rootfs_image.h
                        -DSYM=ove_test_rootfs_cpio ${_extra_args} -P ${embed}
                RESULT_VARIABLE _rc)
            if(NOT _rc EQUAL 0)
                message(FATAL_ERROR "embed ${cpio} failed (${_rc})")
            endif()
        else()
            message(FATAL_ERROR "ove_linux_generate_fixtures: unknown fixture '${fx}'")
        endif()
    endforeach()
    set(${out_var} "${gendir}" PARENT_SCOPE)
endfunction()
