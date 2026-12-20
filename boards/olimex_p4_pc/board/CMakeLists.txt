# Paths from this file: a family build (boards/<family>/members.txt) includes this file from elsewhere
set(LX_BOARD_SRC_DIR "${CMAKE_CURRENT_LIST_DIR}")
idf_component_register(
    SRCS "${LX_BOARD_SRC_DIR}/board.c" "${LX_BOARD_SRC_DIR}/board_display.c" "${LX_BOARD_SRC_DIR}/board_audio.c" "${LX_BOARD_SRC_DIR}/board_buttons.c" "${LX_BOARD_SRC_DIR}/board_rtc.c" "${LX_BOARD_SRC_DIR}/board_ethernet.c"
    INCLUDE_DIRS "${LX_BOARD_SRC_DIR}"
    REQUIRES bsp fatfs vfs sdmmc esp_driver_sdmmc esp_driver_gpio esp_driver_ppa esp_timer esp_lcd esp_hw_support esp_mm esp_driver_i2c esp_driver_i2s eth_ip101
    WHOLE_ARCHIVE       # implements the bsp.h contract: link every file, callers sit in any component
)
# bsp.h through the board table (components/bsp/bsp_board.h): this board's bsp_* functions get the prefix
# olx_ and bsp_board_table.c registers them, so boards can be linked side by side (docs/MULTI_BOARD_PLAN.md)
target_sources(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../../../components/bsp/board/bsp_board_table.c")
target_compile_options(${COMPONENT_LIB} PRIVATE -include bsp_board_rename.h)
target_compile_definitions(${COMPONENT_LIB} PRIVATE BSP_BOARD_PREFIX=olx_)
