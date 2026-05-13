#
# ADS1292R EOG + BLE Project
#
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(nrf_eog)

target_sources(app PRIVATE
  src/main.c
  src/ads1292r.c
)
