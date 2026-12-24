idf_component_register(
    SRCS
        "main.c"
        "app_types.c"
        "dev_config.c"
        "proto/proto_encode.c"
        "track/ringbuf.c"
        "track/uploader.c"
        "track/seq_core.c"
        "track/seq_store.c"
        "audio/tone_gen.c"
        "audio/audio_out.c"
        "light/light_pwm.c"
        "modem/at_parser.c"
        "modem/mqtt_at.c"
        "modem/modem_at.c"
        "modem/modem_mqtt.c"
        "modem/modem_gnss.c"
        "modem/gnss_parse.c"
        "modem/modem_time.c"
        "modem/modem_time_parse.c"
        "ble/ble_proto.c"
        "ble/ble_status.c"
        "nfc/st25dv.c"
        "nfc/st25dv_ndef.c"
        "power/power_mgr.c"
    INCLUDE_DIRS
        "."
        "proto"
        "track"
        "audio"
        "light"
        "modem"
        "ble"
        "nfc"
        "power"
    REQUIRES
        nvs_flash
        esp_timer
        driver
        esp_netif
        bt
    EMBED_FILES
        "certs/mqtt-ca.pem"
)

# driver 组件在 IDF 5.0/5.1 里包含 i2s_std，5.2+ 由 esp_driver_i2s 提供但 driver 仍做兼容转发，
# 所以这里不额外列 esp_driver_i2s，避免在 5.1 上找不到组件。

# M1 实现 BLE GATT 时追加：
#     REQUIRES bt
# 并确保 sdkconfig.defaults 中启用 CONFIG_BT_ENABLED / CONFIG_BT_NIMBLE_ENABLED。
