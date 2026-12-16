if(NOT DEFINED JARVIS_OVERTAKE_HELPER)
    set(JARVIS_OVERTAKE_HELPER "${CMAKE_CURRENT_LIST_DIR}/../windows/overtake_helper.ps1")
endif()
if(NOT EXISTS "${JARVIS_OVERTAKE_HELPER}")
    message(FATAL_ERROR "Overtake helper script not found: ${JARVIS_OVERTAKE_HELPER}")
endif()
file(MAKE_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/generated")
configure_file("${JARVIS_OVERTAKE_HELPER}" "${CMAKE_CURRENT_LIST_DIR}/generated/overtake_helper.ps1" COPYONLY)

idf_component_register(
    SRCS
        "main.c"
        "arc_protocol.c"
        "arc_state.c"
        "provisioning.c"
        "tunnel.c"
        "usb_overtake.c"
        "overtake.c"
        "arc_audio.c"
        "arc_voice.c"
        "arc_ble.c"
        "arc_ota.c"
        "arc_gfx.cpp"
        "arc_filament.cpp"
        "arc_ui.cpp"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "generated/overtake_helper.ps1"
    REQUIRES
        nvs_flash esp_wifi esp_netif esp_event esp_timer esp_pm
        lwip wireguard mbedtls json
        esp32_s3_touch_lcd_1_85B bsp_extra button
        esp_websocket_client esp-sr bt esp_hid esp_coex
        app_update esp_http_server
)
