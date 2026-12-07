# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(blinky)

# target_sources(app PRIVATE src/main.c)
target_sources(app PRIVATE  src/main.c
                            src/hw.c
                            src/led_fx/led_fx.c
                            src/states/states.c
                            src/uart/uart.c
                            src/chg_pins/chg_pins.c
                            src/usbc_sense/usbc_sense.c
                            src/lid_sense/lid_sense.c)

target_include_directories(app PRIVATE src src/states src/uart src/led_fx src/chg_pins src/usbc_sense src/lid_sense)
