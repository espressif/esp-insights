idf_component_register(SRCS "test_esp_diagnostics_str.c"
                            "test_esp_diagnostics_hook.c"
                            "test_esp_diagnostics_heap.c"
                       PRIV_INCLUDE_DIRS "../src"
                       PRIV_REQUIRES unity esp_diagnostics rmaker_common)
