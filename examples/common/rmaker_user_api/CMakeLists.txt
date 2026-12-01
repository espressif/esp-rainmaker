set(srcs "app_rmaker_user_api.c")

if (CONFIG_ENABLE_RM_USER_HELPER_API)
    list(APPEND srcs "app_rmaker_user_helper_api.c" "app_rmaker_user_claim_api.c")
    list(APPEND srcs "rainmaker_cli_handler.c")
    list(APPEND srcs "rmaker_user_api_auto_init.c")
    list(APPEND srcs "rmaker_node_model.c")
    list(APPEND srcs "rmaker_group_model.c")
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "private_include"
                       REQUIRES esp_http_client json mbedtls
                       PRIV_REQUIRES esp_rainmaker esp_event)
