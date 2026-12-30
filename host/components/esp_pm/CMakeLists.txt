# Power management is off (CONFIG_PM_ENABLE is not set); the drivers only need the header.
idf_component_register(INCLUDE_DIRS "$ENV{IDF_PATH}/components/esp_pm/include" REQUIRES esp_common)
