# Pack once on the build host. Keep ESP-IDF's early dependency scan free of side effects.
set(wf_pack_dir "${CMAKE_BINARY_DIR}/wf-pages")
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${PROJECT_DIR}/web/pack_pages.py" "${PROJECT_DIR}/web/monitor.html"
        "${PROJECT_DIR}/web/waterfall.html" "${PROJECT_DIR}/web/quality.js" "${PROJECT_DIR}/web/events.js")
    execute_process(COMMAND "${PYTHON}" "${PROJECT_DIR}/web/pack_pages.py" "${wf_pack_dir}"
                    RESULT_VARIABLE pack_result)
    if(NOT pack_result EQUAL 0)
        message(FATAL_ERROR "Unable to pack monitor and waterfall pages")
    endif()
endif()
idf_component_register(
    SRCS "lan.c" "main.c" "sd_archive.c" "boot_journal.c" "spectrum_gz.c" "usb_host_cdc.c" "wifi_manager.c" "web_server.c" "web_util.c" "spectrum.c" "spectrum_t1.c" "tcp_bridge.c" "spectrogram.c" "wf_v7_sdk.c" "wf_v8_sdk.c" "wf_v8_recover.c" "wf_v7_store.c" "wf_v7_recover.c" "web_waterfall.c" "boot_config.c" "wf_offload.c" "wf_seg_delete.c" "monitor.c" "net_time.c" "http_io_gate.c" "spectrum_http_cache.c" "debug_log_ring.c" "hist_drop_diag.c" "flash_quiet.c" "spectrum_hist_stage.c" "backup_plan.c" "ota_github_client.c" "ota_busy.c" "task_load_sampler.c" "cmdlog_glue.c"
    INCLUDE_DIRS "." "vendor/aswf7"
    REQUIRES esp_eth esp_driver_gpio fatfs sdmmc esp_driver_sdspi esp_driver_spi usb_host_cdc_acm esp_wifi esp_http_server nvs_flash esp_event esp_timer littlefs shproto json mdns esp_http_client mbedtls esp_app_format app_update
    EMBED_FILES "${PROJECT_DIR}/web/index.html" "${PROJECT_DIR}/web/setup.html" "${wf_pack_dir}/waterfall.html.gz" "${PROJECT_DIR}/web/saved.html" "${PROJECT_DIR}/web/system.html" "${PROJECT_DIR}/web/service.html" "${wf_pack_dir}/monitor.html.gz" "${PROJECT_DIR}/web/common-time.js" "${PROJECT_DIR}/web/captive.html"
)

# P0 review (f091b01): механическая защита от повторения "3 spectrum_data_t на
# стеке app_main" — порог = CONFIG_ESP_MAIN_TASK_STACK_SIZE (sdkconfig, 3584 Б).
# -Werror делает это жёстким гейтом сборки; на 2026-09-25 шум от старого кода
# main/* — 0 предупреждений (проверено: -Wframe-larger-than=3584 глобально по
# всем 934 единицам трансляции сборки — тоже 0).
target_compile_options(${COMPONENT_LIB} PRIVATE -Werror=frame-larger-than=3584)

# 1.2.39-t1: журнал команд к прибору (только при AWF_CMDLOG в окружении сборки; без него cmdlog_glue.h даёт заглушки)
if(DEFINED ENV{AWF_CMDLOG})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE AWF_CMDLOG=1)
endif()

# Optional test-build segment limit in bytes; default1MiB.
if(DEFINED WF_SEG_MAX_BYTES)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE WF_SEG_MAX_BYTES=${WF_SEG_MAX_BYTES})
endif()


# Build this archive before the first IDF reconfigure, including dependency setup.
set(WF_RUST_ARCHIVE "${PROJECT_DIR}/rust/target/xtensa-esp32s3-espidf/release/libwf_restore.a")
if(NOT EXISTS "${WF_RUST_ARCHIVE}")
    message(FATAL_ERROR
        "Missing Rust archive: ${WF_RUST_ARCHIVE}. From the repository root run: "
        "cargo +esp build --manifest-path rust/Cargo.toml --locked --release "
        "--target xtensa-esp32s3-espidf -Zbuild-std=core --target-dir rust/target")
endif()
target_link_libraries(${COMPONENT_LIB} PUBLIC "${WF_RUST_ARCHIVE}")
