# ESP Insights Unit Test Application

This directory contains application for running the unit tests regarding the ESP Insights.

## Overview

This test application provides a framework for testing the esp-insights firmware agent functionality.

## Building and Running

To build and run the tests:

```bash
idf.py build
idf.py flash monitor
```

## CI test sequence

The `unit_test_emu_*` CI jobs run the tests on the emulator with `run_test.py` and [tests_sequence.json](tests_sequence.json). The `unit_test_linux` job runs `*` on the host and does not use the sequence.

The sequence works in two steps:

1. `![multi_stage]` runs every single-stage test.
2. Each multi-stage test is then selected by name, once per stage. A stage that resets the chip ends the run, so the test is selected again after the reset.

A new single-stage test runs in CI with no change to the sequence. A new multi-stage test needs its own steps.

The RTC test exists only with `CONFIG_DIAG_DATA_STORE_RTC`. A build with the RAM or flash store has no such test, so the sequence waits at step 2 until it times out. Such a build needs a sequence without the RTC steps.

## Running on the emulator

CI runs these tests on [esp-emu](https://github.com/espressif/esp-emulator), for ESP32-C3 and ESP32-S3 on IDF v5.4 and v6.0. One more ESP32-S3 job uses the ESP32 RTC store sizes from [sdkconfig.ci.rtc_small](sdkconfig.ci.rtc_small). To run the tests the same way locally:

`--wait-menu` waits until the emulator accepts the connection and the Unity menu is ready.

```bash
idf.py set-target esp32c3 && idf.py build
idf.py merge-bin -o merged.bin
esp-emu --chip esp32c3 --firmware build/merged.bin --uart-tcp 127.0.0.1:5555 &
python3 run_test.py socket://127.0.0.1:5555 --no-toggle --wait-menu 120 --sequence tests_sequence.json --log-file result.txt
```
