# main = home_monitor.c (from Coridium CMSIS/home_monitor.c), compiled unchanged, plus the ESP32 entry point.
# Layers: main -> coridium_web (httpd, <?web ?> engine, SD pages)
#              -> coridium_shim (wifi.h + runtime calls on ESP-IDF).
# coridium_web scans this component's objects for the web symbol table, so
# home_monitor.c's globals become /?name and <?web ?> names.
set(SHARED "${CMAKE_CURRENT_LIST_DIR}/../shared")

idf_component_register(
    SRCS "home_monitor.c" "esp32_main.c"
    PRIV_INCLUDE_DIRS "${SHARED}"
    # Not coridium_web: it depends on THIS component's objects (symbol scan),
    # so requiring it here would be a build cycle. Nothing here needs its
    # headers; IDF links every project component, which resolves the calls.
    PRIV_REQUIRES coridium_shim
)

# Written for the Coridium bare-metal toolchain; keep IDF's stricter defaults
# from turning its benign warnings (format widths, unused statics) into errors.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error -Wno-format -Wno-unused-function -Wno-unused-variable)
