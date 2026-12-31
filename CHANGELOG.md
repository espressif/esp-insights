## [Unreleased]

- esp_diagnostics: Report the external heap metrics on every target with PSRAM enabled. They were gated on `CONFIG_ESP32_SPIRAM_SUPPORT`, which ESP-IDF defines only for the ESP32, as the old name of `CONFIG_SPIRAM`.
- esp_insights: A burst of low memory events queues one send. Each event queued its own send, and a burst could fill the RainMaker work queue.
- esp_insights: Send at once when MQTT connects, if the boot message is still unsent. This covers every transport that publishes through the rmaker_common MQTT glue, such as the built-in MQTT transport and the one in RainMaker apps. The glue drops a publish while it connects, and the first send after a boot comes in that window. The boot message then waited for the next periodic send. A crash before that overwrote the core dump, so the earlier crash was never reported.
- esp_insights: After a failed send, a low memory event does not queue a send. The next periodic send or an MQTT connect sends again. While MQTT connects, each dropped publish logged a warning. With a full store, that log posted the event again, and the sends looped.
- esp_insights: Metadata in flight is not sent again until its ack is overdue. Two sends back to back, such as the first send and an MQTT connect, sent it twice after a firmware update.

## 17-Dec-2026 (esp_insights 1.4.0, esp_diagnostics 1.4.0, esp_diag_data_store 1.2.0)

- esp_insights: Allow `ESP_INSIGHTS_COREDUMP_ENABLE` on ESP-IDF v6.0 and later. It depended on `ESP_COREDUMP_DATA_FORMAT_ELF`, which v6.0 removed along with the binary core dump format, so the option could not be enabled and no crash summary reached Insights. It now depends on a core dump to flash that is not in the binary format.
- esp_diagnostics: Fix the TLV log argument parser.
  - `%%` consumed an argument, and a `*` width or precision did not. Later arguments were read from the wrong slots, so a `%s` could crash.
  - A `%s` longer than 255 bytes had its length wrapped. A `%.*s` is now read only up to its precision.
  - A `%s` that does not fit the argument buffer is now cut to fit. Before, it was dropped and parsing stopped.
  - `%U` and `%O` are stored as unsigned long. `%Ld`, `%Lu` and `%qd` are read as long long, and `%hf` as double.
  - An incomplete conversion at the end of the format is ignored.
- esp_diagnostics: Capture `ESP_LOGx` logs on ESP-IDF v5.5 and later. Since v5.5, `ESP_LOGx` prints through `esp_log()`, which the log hook did not wrap, so only direct `esp_log_write()` and `esp_log_writev()` calls were recorded. The hook now also wraps `esp_log()`, as espressif/esp-now does.
- esp_diagnostics: `esp_diag_log_hook_init()` rejects a NULL config or callback.
- esp_diagnostics: Add `esp_diag_log_hook_deinit()`, so the log hook can be initialized again.
- esp_diagnostics: Report a heap allocation failure from the work queue, not from inside the failed allocation.
  - Reporting inside the allocation could deadlock when the failing task held the data store lock.
  - The event names the task whose allocation failed.
  - An allocation that fails while the report runs is not reported again.
  - Failures while a report is pending are merged into that report, and the heap metrics in it are read when it runs, not at the failure.
- esp_diagnostics: Heap and Wi-Fi metrics init fails if its timer cannot be created. Deinit waits until the timer delete is queued.
- esp_diagnostics: A very long metrics interval no longer overflows to a 0-tick timer period, which asserted.
- esp_insights: Bound every length when encoding a log record read back from RTC memory. Encode `INT_MIN` arguments correctly.
- esp_insights: `esp_insights_transport_register()` returns the transport init error and registers nothing. An `ESP_ERR_INVALID_STATE` from the init is returned as `ESP_FAIL`, because it means "already registered" to callers.
- esp_insights: `esp_insights_init()` fails and collects nothing when the transport init fails, for example with an empty HTTPS host. Before, it returned `ESP_OK`.
- esp_insights: Check the MQTT connection parameter allocation and clean up when factory init fails.
- esp_insights: `esp_insights_cmd_resp_enable()` returns `ESP_ERR_NOT_SUPPORTED` when command-response is not built in. `esp_insights_init()` then logs no error.
- esp_diagnostics: Bound the value copy when reporting a metric or variable.
  - A non-string value larger than the value field is rejected with `ESP_ERR_INVALID_ARG`. It used to overflow a stack copy.
  - A string is copied up to `val_sz` bytes or a NUL, and cut to 31 characters. A direct caller of `esp_diag_metrics_report()`, `esp_diag_variable_report()` or their `_add` forms should pass `strlen()` as `val_sz` for a string. A `val_sz` of 0 still copies the whole string. A pointer size would cut it.
  - For the other types, `val_sz` must be at most 8 bytes. A larger one used to be accepted, but only 8 bytes were sent.
  - `*_report_str()` and `*_add_str()` reject a NULL string.
- esp_diagnostics: Registering a metric or variable warns when its key, or its tag with metadata 2.0, is longer than 15 characters. Data points carry only 15 characters, so their data would not match the metadata.
- esp_diagnostics: The PSRAM heap metric `ext_min_free_ever` is now `ext_min_free`. The old key was cut in data points, so its data never matched its metadata.
- esp_diagnostics: Report the Wi-Fi SSID by its length. A 32-byte SSID has no NUL and was read past its field. It is kept as 31 characters. An SSID with length 0 is reported empty.
- esp_diagnostics: An SSID change to a prefix of the old SSID is now reported.
- esp_insights: A late ack does not release critical data that was not sent yet.
  - The send timeout forgets the message, so a late ack for it is ignored. A timeout callback that runs late, after the next message is sent, leaves that message alone.
  - A data ack is applied once, because msg ids are reused.
- esp_insights: A send-failed event ends the data send only when it is for the data message.
- esp_insights: A send requested while one is in progress, such as on a low-memory event, runs when that send ends.
- esp_insights: A boot or config message still unacked after the 30 s send timeout is sent again.
- esp_insights: The config report after a command is not sent again on every reporting run. A failed send is retried.
- esp_insights: Fix the build with command-response enabled and both metrics and variables disabled.
- esp_insights: The HTTPS transport returns -1 on error, not an `esp_err_t` that callers read as a msg id.
- esp_insights: Handle a send-failed event without event data.
- esp_diag_data_store: Post the low-memory event once while free space is below the watermark, not on every write.
  - Each release or discard arms it again. While the store stays below the watermark, the next write posts it once more, so a consumer drains until the store recovers.
  - A failed post arms it again. A critical write that fails for lack of space posts it again, so a consumer that missed it still drains the store.
  - Code that subscribes to this event gets one event per crossing and one after each drain, instead of one per write.
- esp_diag_data_store: Post the write-fail event with the caller's data length, and post events with the lock released.
- esp_diag_data_store: Close the NVS handle used for the boot counter. A missing boot count keeps the generation id.
- esp_diag_data_store: Limit `RAM_STORE_DATA_SIZE` to 32767, since buffer offsets are 16 bits wide. A larger value never worked. Such a config now gets the default 6144: set it explicitly.
- esp_diagnostics: Fix `esp_diag_task_snapshot_get()`.
  - It wrote one entry per task, past the end of the caller's array when `size` was smaller than the task count.
  - It stalled the other core with interrupts disabled. If that core held the kernel lock, `eTaskGetState()` waited on it forever. It also returned in that state when its allocation failed.
  - It now suspends the scheduler on every core, as `esp_backtrace_print_all_tasks()` does. It must be called from a task.
  - From an ISR, or while the scheduler is not running, it returns 0 and `esp_diag_task_snapshot_dump()` does nothing.
  - The backtrace of a running task starts from its current frame, not from its stale saved context.
- esp_diagnostics: Fix the task backtrace.
  - It wrote past its 16-entry array on deep stacks.
  - For a task that yielded, it now starts from the solicited frame, so no caller is skipped.
- esp_insights: `esp_insights_enable()` works again after `esp_insights_disable()`.
  - Disable deinitialises the log hook, so the next enable can initialise it.
  - The node id is kept until `esp_insights_deinit()`, because the transports point to it. A different node id passed to init or enable meanwhile is ignored, with a warning.
  - `read_buf` is freed with the other buffers.
- esp_insights: Late callbacks after disable do not touch freed memory.
  - `data_lock` is created once and kept. The periodic entry is static.
  - Timer callbacks check `enabled` and their timer handle under the lock, so a timer being deleted is not re-armed, even when the callback runs after the next enable.
  - Work that runs after disable returns early.
- esp_insights: The cleanup that disable queues skips when an enable started after it was queued. When the work queue is full, the buffers are kept for the next enable or for deinit.
- esp_insights: Disable stops the send timeout timer. Enable clears the state of a send that was in flight at disable, so sends resume.
- esp_insights: `esp_insights_init()` after `esp_insights_disable()` calls `esp_insights_enable()`. Before, it set up the transport again, and with MQTT the connect failed and stopped the shared work queue.
- esp_insights: A disable and enable before the work queue starts queues no second first call.
- esp_insights: A failed enable undoes what it set up.
- esp_insights: `esp_insights_send_data()` returns `ESP_ERR_INVALID_STATE` when Insights is not enabled.
- esp_diag_data_store: Deinit takes both locks and keeps them, so a waiting writer never uses a deleted lock. `rtc_store_critical_data_read_and_release()` releases the bytes read.
- esp_diag_data_store: The checks that depend on the reset reason run once per boot. Initialising the store again in the same boot keeps its data.
- esp_insights requires esp_diagnostics ^1.4.0 (1.4.0 or a later 1.x, for `esp_diag_log_hook_deinit()`) and esp_diag_data_store ~1.2.0.
- esp_insights: Reject a command payload that is malformed, nested more than 8 levels deep or contains a CBOR tag, before it is parsed. tinycbor recurses once per nesting level, so a deeply nested payload overflowed the stack. Its pretty printer also recurses once per tag.
- esp_insights: The CBOR debug dump (`CONFIG_ESP_INSIGHTS_DEBUG_ENABLED`) uses tinycbor's pretty printer. The old dump freed the same iterator twice on a malformed payload, and did not check its allocations.

## 08-Dec-2026 (CBOR Encoder Overflow Fix)

- esp_insights: Do not send a message that does not fit the send buffer.
  - On overflow, tinycbor's encoded size was not valid. A wrong length was sent, and the transport read past the buffer.
  - The encoder now returns 0 on overflow, and the message is not sent.
- esp_insights: When the data message overflows, the critical data is encoded again on its own. Critical records that still do not fit are dropped, so they do not block later data.
- esp_insights: A core dump summary that does not fit is erased, and the boot info is sent without it.
- esp_insights: Metadata that does not fit is logged once per boot and metadata version, with the bytes missing and the option to raise.
- Bump component version: esp_insights 1.3.8

## 01-Dec-2026 (Command Response Parser Fix)

- esp_insights: Bound the command path depth in the command-response parser. Entries whose `"n"` path is deeper than the supported depth are rejected and not executed.
- esp_insights: Validate the command depth and command store capacity when registering a command-response handler.
- esp_insights: Handle malformed command-response payloads without crashing. Non-string top-level keys and entries with wrong value types (non-map entries, non-string path elements) are skipped, a non-bool `"v"` is ignored, and a non-array `config` or a CBOR decode error ends parsing with a `payload error` response. These used to trip tinycbor's asserts, or loop on a value that can't be skipped.
- Bump component version: esp_insights 1.3.5

## 06-Nov-2026 (Example Core Dump Stack Size Fix)

- examples: Raise `CONFIG_ESP32_CORE_DUMP_STACK_SIZE` from 1024 to 2048 in `minimal_diagnostics`, `diagnostics_smoke_test` and the `minimal_diagnostics` README.
  - With 1024, the core dump overflows its stack while it is saved to flash. No crash backtrace reaches Insights.
  - This happens on IDF v5.5. IDF v6.0 always uses SHA256 and needs even more stack.
  - Projects that copied 1024 from the examples or the README should raise it to 2048.

## 29-Jun-2026 (ESP32-C2 ESP-IDF v6.0 Fix)

- esp_insights: Require `esp_diag_data_store ~1.1.1` (was pinned to `1.1.0`). 1.1.1 guards the RTC store on `SOC_RTC_MEM_SUPPORTED`, so chips without RTC retention RAM (e.g. ESP32-C2) fall back to the RAM store instead of failing to build under ESP-IDF v6.0 (where `RTC_NOINIT_ATTR` is a hard error on such chips).
- Bump component version: esp_insights 1.3.4

## 17-Apr-2026 (Linux Unit Test Infrastructure)

- esp_diag_data_store: Add Linux host target support for RAM data store (RTC store remains ESP-only)
- Add unit tests for esp_diag_data_store covering read/write/release flows
- CI: Add Linux unit test job
- Bump component version: esp_diag_data_store 1.1.1

## 16-Apr-2026 (ESP-IDF v6.0 Support)

- Add ESP-IDF v6.0 compatibility:
  - esp_insights: Guard `esp_core_dump.h` include for when coredump is disabled
  - esp_insights: Fix `project_include.cmake` for IDF v6.0 CMake target ordering
  - esp_diagnostics: Add compat defines for WIFI_BW_HT20/HT40 rename (WIFI_BW20/BW40)
  - Fix pre-existing codespell typos
- CI: Add IDF v6.0 build job
- CI: Remove forced `idf-component-manager` upgrade that broke older IDF builds
- Bump component versions: esp_insights 1.3.3, esp_diagnostics 1.3.3

## 26-Aug-2025 (Stable Release)

- With this release we drop the beta tag in README
- Bug Fixes:
  - WDT trigger on crash_dump cbor encoding
  - Incorrect data_send timer reset causing data send stop
  - Command Response: Critical crash fixed
  - Fixed log wrap linking errors on latest ESP-IDFs
  - Fixed latest changes in docs not built
- Features/Support:
  - Dropped IDF 4.x support from main branch (For IDF 4.x support you may refer to idf_4_x_compat branch)
  - Configurable polling interval for Wi-Fi and heap metrics

## 24-Jul-2024 (Command Response Framework and Components update)
- Added support for command response framework
  - To demonstrate this, a simple reboot command has been added. Admins can trigger this command from the Insights dashboard (under Node's Settings tab) to reboot the device.
  - This feature is currently supported only for nodes claimed from the RainMaker CLI and when MQTT transport is enabled.
- Updated components:
  - Updated the rmaker_common submodule.
  - Bumped up the component versions for `esp_diagnostics` and `esp_insights`.

## 23-Feb-2024 (Added support for new metadata structure 2.0)

- This change has been introduced for better management of metrics and variables hierarchy
- A metric or variable is now uniquely identified by a combination of tag and key, instead of just the key. eg. heap.free instead of free.
- The APIs also have similar changes, since tag is now required to be passed. e.g.,
    ```c
      // Existing APIs:
      esp_err_t esp_diag_metrics_add_int(const char *key, int32_t i);
      esp_err_t esp_diag_variable_add_int(const char *key, int32_t i);

      // Updated APIs(Please note the extra parameter `tag`):
      esp_err_t esp_diag_metrics_report_int(const char *tag, const char *key, int32_t i);
      esp_err_t esp_diag_variable_report_int(const char *tag, const char *key, int32_t i);
    ```
    - Please refer respective header files for new API description
  > **Note that this is a breaking change. Once you move a node to use metadata 2.0, the metrics screen will stop showing the older data reported.**
-  To avoid this breakage, moving to 2.0 is currently optional and developers can continue using older metadata format.
   ```bash
   Component config > ESP Insights > Use older metadata format (1.0)
   ```
-  Using metadata 2.0 is disabled by default in the SDK, but enabled in all examples. **It is strongly recommended to move to 2.0, since the subsequent features (like runtime enabling of metrics, variable, etc.)**
