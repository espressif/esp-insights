idf_component_register(SRCS "test_cmd_resp.c"
                            "test_esp_insights_encoder.c"
                            "test_esp_insights_robust.c"
                            "test_esp_insights_transport.c"
                            "test_esp_insights_lifecycle.c"
                            "test_esp_insights_send.c"
                            "test_fake_wifi.c"
                       PRIV_INCLUDE_DIRS "../src"
                       PRIV_REQUIRES unity cbor rmaker_common esp_insights esp_diagnostics esp_diag_data_store nvs_flash esp_event esp_netif esp_wifi)

# Lets the tests act as if Wi-Fi were connected
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_wifi_sta_get_ap_info")
