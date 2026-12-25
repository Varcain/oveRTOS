# oveRTOS Application Language Support
#
# Provides ove_apply_app_language(TARGET) — call after add_executable().
# Reads OVE_APP_LANG from ove_config.cmake (already included).
#
# C:    adds APP_SOURCES as-is
# C++:  sets C++23, adds -fno-exceptions -fno-rtti unless OVE_CXX_NOEXCEPT_NORTTI=OFF
# Rust: delegates to ove_rust.cmake
# Zig:  delegates to ove_zig.cmake

function(ove_apply_app_language TARGET)
    if(NOT DEFINED OVE_APP_LANG)
        set(OVE_APP_LANG "c")
    endif()

    if(OVE_APP_LANG STREQUAL "c")
        # Standard C: add sources directly
        target_sources(${TARGET} PRIVATE ${APP_SOURCES})

    elseif(OVE_APP_LANG STREQUAL "cpp")
        # C++: set standard and add flags (CXX enabled by ove_setup_project)
        set_property(TARGET ${TARGET} PROPERTY CXX_STANDARD 23)
        set_property(TARGET ${TARGET} PROPERTY CXX_STANDARD_REQUIRED ON)
        if(NOT DEFINED OVE_CXX_NOEXCEPT_NORTTI)
            option(OVE_CXX_NOEXCEPT_NORTTI
                "Compile C++ with -fno-exceptions -fno-rtti (smaller firmware)" ON)
        endif()
        if(OVE_CXX_NOEXCEPT_NORTTI)
            target_compile_options(${TARGET} PRIVATE
                $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
                $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
            )
        endif()
        target_sources(${TARGET} PRIVATE ${APP_SOURCES})

    elseif(OVE_APP_LANG STREQUAL "rust")
        # Rust: delegate to cargo-based build
        include(${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ove_rust.cmake)
        ove_build_rust_crate(${TARGET})

    elseif(OVE_APP_LANG STREQUAL "zig")
        # Zig: delegate to zig build-lib
        include(${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ove_zig.cmake)
        ove_build_zig_lib(${TARGET})

    else()
        message(FATAL_ERROR "Unknown OVE_APP_LANG: ${OVE_APP_LANG}")
    endif()

    # Companion C/C++ sources (e.g. legacy model data for non-C apps)
    if(DEFINED APP_C_COMPANION_SOURCES AND APP_C_COMPANION_SOURCES)
        target_sources(${TARGET} PRIVATE ${APP_C_COMPANION_SOURCES})
        if(DEFINED APP_C_COMPANION_INCLUDES AND APP_C_COMPANION_INCLUDES)
            target_include_directories(${TARGET} PRIVATE ${APP_C_COMPANION_INCLUDES})
        endif()
    endif()

    # Generate and link model data from models/*.tflite when inference is enabled
    if(OVE_INFER)
        include(${OVE_DIR}/cmake/OveModels.cmake)
        ove_generate_models(${TARGET})
    endif()
endfunction()
