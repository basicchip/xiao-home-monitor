# coridium_web -- the RP2350 W-variant web stack, built for ESP-IDF:
#   lwIP httpd.c (IDF's copy + CMSIS/wifi/httpd_remoteip.patch) + IDF's fs.c,
#   the shared CMSIS/wifi <?web ?> engine and C symbol backend, the ESP32
#   glue (esp32_web.c: SD-card pages, web_printf), and the generated web
#   symbol table for home_monitor.c.
#
# CMSIS/wifi is deliberately NOT an include directory: it holds the RP2350's
# lwipopts.h, which would shadow ESP-IDF's. Its sources find their own headers
# by relative path.
set(SHARED  "${CMAKE_CURRENT_LIST_DIR}/../../shared")
set(TOOLS   "${CMAKE_CURRENT_LIST_DIR}/../../tools")
set(IDF_HTTP "${IDF_PATH}/components/lwip/lwip/src/apps/http")

idf_component_register(
    SRCS "esp32_web.c"
         "lwip_httpd/httpd.c"
         "${IDF_HTTP}/fs.c"
         "${SHARED}/web_template.c"
         "${SHARED}/web_hooks.c"
         "${SHARED}/web_runtime.c"
         "${SHARED}/localtime.c"
    PRIV_INCLUDE_DIRS "include_fwd" "lwip_httpd"
    REQUIRES lwip coridium_shim
    PRIV_REQUIRES fatfs sdmmc esp_driver_sdspi esp_driver_spi
)

# httpd configuration -- mirrors CMSIS/wifi/lwipopts.h's httpd block, minus
# POST/SUBSCRIBE (those served the WeMo emulation, since removed). Applied to
# this component only; IDF's own lwIP build doesn't compile httpd at all.
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    LWIP_HTTPD_CGI=1
    LWIP_HTTPD_SSI=0
    LWIP_HTTPD_CUSTOM_FILES=1
    LWIP_HTTPD_DYNAMIC_HEADERS=1
    LWIP_HTTPD_FILE_EXTENSION=1
    LWIP_HTTPD_SUPPORT_POST=0
    USE_WIFI=1
    WEB_PRINTF_EXTERNAL=1
    PAGE_BUF_SZ=65536       # web_template.h default is 32 KB (RP2350W RAM); 286 KB free here
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error -Wno-format -Wno-unused-function -Wno-unused-variable)

# ---- web symbol table: scan home_monitor.c's object (main component) -------
# Same tool MiC runs for the RP2350 build. Exposes home_monitor.c's external
# globals + zero/int-arg functions to /?name and <?web ?>.
idf_build_get_property(python PYTHON)
set(WEBSYM_OUT "${CMAKE_CURRENT_BINARY_DIR}/web_symtab.c")
add_custom_command(
    OUTPUT  "${WEBSYM_OUT}"
    COMMAND "${python}" "${TOOLS}/websym_scan.py" "$<TARGET_OBJECTS:__idf_main>" -o "${WEBSYM_OUT}"
            --exclude "main,main_embedded,app_main,call_basic,call_basic_argv,sym_lookup_at,web_user_setup,web_user_loop"
    DEPENDS "$<TARGET_OBJECTS:__idf_main>" "${TOOLS}/websym_scan.py"
    COMMAND_EXPAND_LISTS
    VERBATIM
)
set_source_files_properties("${WEBSYM_OUT}" PROPERTIES GENERATED TRUE)
target_sources(${COMPONENT_LIB} PRIVATE "${WEBSYM_OUT}")

# ---- built-in pages: bin/Examples -> read-only FAT "storage" partition -----
# Served when no microSD card is mounted (plain XIAO S3). Same files, same
# names as on the card: index.html redirects to home_monitor.html, and every
# page links /home_monitor.css. configure_file makes CMake re-run when a page
# changes; IDF regenerates the image every build, and `idf.py flash` writes it
# (FLASH_IN_PROJECT).
set(PAGES_SRC "${CMAKE_CURRENT_LIST_DIR}/../../pages")
set(PAGES_DIR "${CMAKE_BINARY_DIR}/pages")
foreach(p index.html home_monitor.html home_monitor.css home_schedule.html
          home_trends.html home_diag.html home_nodes.html home_sensors.html
          home_tools.html)
    configure_file("${PAGES_SRC}/${p}" "${PAGES_DIR}/${p}" COPYONLY)
endforeach()
fatfs_create_rawflash_image(storage "${PAGES_DIR}" FLASH_IN_PROJECT)
