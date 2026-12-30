idf_component_register(SRCS "esp_netif_sim.c" INCLUDE_DIRS "$ENV{IDF_PATH}/components/esp_netif/include"
                       REQUIRES esp_event esp_common)
