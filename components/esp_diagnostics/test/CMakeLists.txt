idf_component_register(SRCS "test_esp_diagnostics_str.c"
                            "test_esp_diagnostics_log.c"
                            "test_esp_diagnostics_hook.c"
                            "test_esp_diagnostics_heap.c"
                            "test_esp_diagnostics_copy.c"
                            "test_esp_diagnostics_snapshot.c"
                       PRIV_INCLUDE_DIRS "../src"
                       PRIV_REQUIRES unity esp_diagnostics rmaker_common esp_event esp_netif esp_wifi)
