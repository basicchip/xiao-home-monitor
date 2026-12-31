# ESP-IDF project: battery/solar soil moisture node on a Seeed XIAO ESP32-C6.
# Port of soil_moisture.bas (Coridium ARMbasic) (RP2040W + LPC812 wake controller):
# the C6's own deep sleep replaces the LPC812.
cmake_minimum_required(VERSION 3.22)
# Firmware version, an integer: OTA installs <node>.bin only when <node>.ver on
# the OTA server AND the image's own version are both greater than the running one.
set(PROJECT_VER "6")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(soil_node)
