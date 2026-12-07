# Unified white-hook-framework build module:
#   - libwhite_hook.so  (EasyHook Dobby + LSPlant + in-process WID2 Ed25519 gate + hotpatch loader)
#   - white_hookd       (Unified daemon: WID2 300s grace gate + ZIP patch manager + kernel charger)

option(EASY_HOOK_BUILD_WHITE_FRAMEWORK "Build unified white_hookd and libwhite_hook.so" OFF)

if(ANDROID AND EASY_HOOK_BUILD_WHITE_FRAMEWORK)
    set(WHITE_FW_DIR "${CMAKE_CURRENT_SOURCE_DIR}/plugins/white-framework")
    set(WHITE_SODIUM_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../ZUI-WHITE-FRAMEWORK/idverify/output/build/libsodium"
        CACHE PATH "Path to prebuilt Android arm64 static libsodium")
    set(WHITE_CHARGER_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../ZUI-WHITE-FRAMEWORK/ZUI-CHARGER"
        CACHE PATH "Path to ZUI-CHARGER direct kernel charger sources")

    if(NOT EXISTS "${WHITE_SODIUM_ROOT}/lib/libsodium.a")
        message(FATAL_ERROR "libsodium.a not found at ${WHITE_SODIUM_ROOT}/lib/libsodium.a")
    endif()

    add_library(white_sodium_static STATIC IMPORTED)
    set_target_properties(white_sodium_static PROPERTIES
        IMPORTED_LOCATION "${WHITE_SODIUM_ROOT}/lib/libsodium.a"
        INTERFACE_INCLUDE_DIRECTORIES "${WHITE_SODIUM_ROOT}/include"
        INTERFACE_COMPILE_DEFINITIONS "SODIUM_STATIC=1"
    )

    # 1) Unified EasyHook Runtime SO -> libwhite_hook.so
    add_library(white_hook_rt_objects OBJECT
        "${WHITE_FW_DIR}/common/wid2_verifier.cpp"
        "${WHITE_FW_DIR}/runtime/white_hook_runtime.cpp"
    )
    target_include_directories(white_hook_rt_objects PRIVATE
        include
        "${WHITE_FW_DIR}"
        "${WHITE_SODIUM_ROOT}/include"
    )
    target_compile_definitions(white_hook_rt_objects PRIVATE SODIUM_STATIC=1)
    target_link_libraries(white_hook_rt_objects PRIVATE easy_hook_user_options)
    set_target_properties(white_hook_rt_objects PROPERTIES CXX_SCAN_FOR_MODULES OFF)

    add_library(white_hook SHARED ${EASY_HOOK_FRAMEWORK_SOURCES})
    set_target_properties(white_hook PROPERTIES
        OUTPUT_NAME white_hook
        C_VISIBILITY_PRESET hidden
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        CXX_SCAN_FOR_MODULES OFF
    )
    target_include_directories(white_hook PUBLIC include)
    target_link_options(white_hook PRIVATE
        -Wl,--exclude-libs,ALL
        -Wl,--gc-sections
        -Wl,-z,relro
        -Wl,-z,now
    )
    target_link_libraries(white_hook
        PRIVATE
            easy_hook_strict_options
            white_hook_rt_objects
            dobby_static
            lsplant_static
            white_sodium_static
            log
            dl
    )

    # 2) Unified System Daemon -> white_hookd (ID Verify + 300s Grace + ZIP Patcher + Direct Kernel Charger)
    add_executable(white_hookd
        "${WHITE_FW_DIR}/common/wid2_verifier.cpp"
        "${WHITE_FW_DIR}/daemon/white_hookd_main.cpp"
        "${WHITE_CHARGER_ROOT}/src/common.cpp"
        "${WHITE_CHARGER_ROOT}/src/kernel_charger.cpp"
        "${WHITE_CHARGER_ROOT}/src/charger_bridge.cpp"
        "${WHITE_CHARGER_ROOT}/src/horae_bridge.cpp"
    )
    target_include_directories(white_hookd PRIVATE
        "${WHITE_FW_DIR}"
        "${WHITE_CHARGER_ROOT}/include"
        "${WHITE_SODIUM_ROOT}/include"
    )
    target_compile_features(white_hookd PRIVATE cxx_std_20)
    target_compile_definitions(white_hookd PRIVATE SODIUM_STATIC=1)
    target_compile_options(white_hookd PRIVATE
        -Wall -Wextra
        -fvisibility=hidden
        -ffunction-sections
        -fdata-sections
        -fstack-protector-strong
    )
    target_link_options(white_hookd PRIVATE
        -Wl,--gc-sections
        -Wl,--exclude-libs,ALL
        -Wl,-z,relro
        -Wl,-z,now
    )
    target_link_libraries(white_hookd
        PRIVATE
            white_sodium_static
            z
            log
            dl
    )
    set_target_properties(white_hookd PROPERTIES CXX_SCAN_FOR_MODULES OFF)
endif()
