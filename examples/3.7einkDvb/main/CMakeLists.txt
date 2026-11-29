idf_component_register(
    SRCS
        "main.c"
        "board/board.c"
        "pmic/axp2101.c"
        "rtc/pcf8563.c"
        "imu/msa321.c"
        "imu/imu_app.c"
        "nfc_driver/nfc_driver.c"
        "screen_driver/screen_driver.c"
        "screen_driver/screen_rotation.c"
        "screen_ui/screen_ui.c"
        "content/lunar.c"
        "content/content_page.c"
        "content/cjk_font.c"
        "content/weather.c"
        "qrcode/qrcode.c"
        "tf_card/tf_card.c"
        "wifi_mgr/wifi_mgr.c"
        "wifi_mgr/netcfg.c"
        "wifi_mgr/mdns_adv.c"
        "power_mgr/power_mgr.c"
        "web_server/web_server.c"
    INCLUDE_DIRS
        "."
        "board"
        "pmic"
        "rtc"
        "imu"
        "nfc_driver"
        "screen_driver"
        "screen_ui"
        "content"
        "qrcode"
        "tf_card"
        "wifi_mgr"
        "power_mgr"
        "web_server"
        "${CMAKE_CURRENT_BINARY_DIR}"
    PRIV_REQUIRES
        json
        mbedtls
        esp_http_client
        esp_driver_spi
        esp_driver_gpio
        esp_driver_i2c
        esp_common
        esp_partition
        esp_timer
        esp_wifi
        esp_netif
        esp_event
        nvs_flash
        esp_http_server
        lwip
        fatfs
        sdmmc
    EMBED_FILES
        "web_server/www/index.html"
        "web_server/www/eink_pipeline.js"
        "web_server/www/vue.global.prod.js"
        "content/cjk16.bin"
        "screen_driver/defaults/pic0.bin"
)

# RTC fallback timestamp: regenerated on every build so an incremental build
# does not keep the date pcf8563.c was last compiled on.
set(RTC_BUILD_STAMP "${CMAKE_CURRENT_BINARY_DIR}/rtc_build_stamp.h")
add_custom_target(rtc_build_stamp
    COMMAND ${CMAKE_COMMAND} -DOUT=${RTC_BUILD_STAMP}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/rtc/gen_build_stamp.cmake
    BYPRODUCTS ${RTC_BUILD_STAMP}
    COMMENT "Generating RTC build stamp"
    VERBATIM)
add_dependencies(${COMPONENT_LIB} rtc_build_stamp)
