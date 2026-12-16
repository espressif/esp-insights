idf_component_register(SRCS "test_esp_diagnostics_str.c"
                            "test_esp_diagnostics_log.c"
                            "test_esp_diagnostics_hook.c"
                       PRIV_REQUIRES unity esp_diagnostics)
