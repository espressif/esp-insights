idf_component_register(SRCS "test_cmd_resp.c"
                            "test_esp_insights_encoder.c"
                            "test_esp_insights_robust.c"
                            "test_esp_insights_transport.c"
                       PRIV_INCLUDE_DIRS "../src"
                       PRIV_REQUIRES unity cbor rmaker_common esp_insights esp_diagnostics esp_diag_data_store)
