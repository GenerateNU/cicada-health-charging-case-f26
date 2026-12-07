# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(blinky)

# target_sources(app PRIVATE src/main.c)
target_sources(app PRIVATE  src/main.c 
                            src/led_fx/led_fx.c
                            src/chg_pins/chg_pins.c
                            src/lid_sense/lid_sense.c
                            src/usbc_sense/usbc_sense.c
                            src/uv_led/uv_led.c)