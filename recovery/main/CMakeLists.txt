idf_component_register(
    SRCS "recovery_main.c"
    INCLUDE_DIRS "."
    REQUIRES bsp bt mbedtls nvs_flash spi_flash
)
