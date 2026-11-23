idf_component_register(SRCS "rmaker_data.c"
                       INCLUDE_DIRS "include"
                       REQUIRES rmaker_user_api
                       PRIV_REQUIRES esp_event esp_rainmaker json nvs_flash)
