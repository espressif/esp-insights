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

The board CI jobs (`unit_test_esp32`, `unit_test_esp32C3`) run the tests with `run_test.py` and [tests_sequence.json](tests_sequence.json). The `unit_test_linux` job runs `*` on the host and does not use the sequence.

The sequence works in two steps:

1. `![multi_stage]` runs every single-stage test.
2. Each multi-stage test is then selected by name, once per stage. A stage that resets the chip ends the run, so the test is selected again after the reset.

A new single-stage test runs in CI with no change to the sequence. A new multi-stage test needs its own steps.

The RTC test exists only with `CONFIG_DIAG_DATA_STORE_RTC`. A build with the RAM or flash store has no such test, so the sequence waits at step 2 until it times out. Such a build needs a sequence without the RTC steps.
