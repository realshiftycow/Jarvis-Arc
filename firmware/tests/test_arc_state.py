import os
import re
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent

# These shims let the host link the real state and scene-selection code.
HOST_HEADERS = {
    "esp_attr.h": """
#include <string.h>
#define DRAM_ATTR
#define IRAM_ATTR
#define RTC_NOINIT_ATTR
#define NOINLINE_ATTR __attribute__((noinline))
static inline size_t host_strlcpy(char *dst, const char *src, size_t size)
{
    const size_t len = strlen(src);
    if (size) {
        const size_t count = len < size ? len : size - 1;
        memcpy(dst, src, count);
        dst[count] = 0;
    }
    return len;
}
#define strlcpy host_strlcpy
""",
    "esp_err.h": "typedef int esp_err_t;\n",
    "esp_heap_caps.h": """
#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
static inline void *heap_caps_calloc(size_t count, size_t size, unsigned caps)
{
    (void)caps;
    return calloc(count, size);
}
static inline void *heap_caps_malloc(size_t size, unsigned caps)
{
    (void)caps;
    return malloc(size);
}
#define heap_caps_free free
""",
    "esp_system.h": """
typedef enum {
    ESP_RST_UNKNOWN, ESP_RST_PANIC, ESP_RST_INT_WDT, ESP_RST_TASK_WDT, ESP_RST_WDT, ESP_RST_BROWNOUT,
} esp_reset_reason_t;
static inline esp_reset_reason_t esp_reset_reason(void) { return ESP_RST_UNKNOWN; }
""",
    "esp_timer.h": """
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C"
#endif
int64_t esp_timer_get_time(void);
""",
    "freertos/FreeRTOS.h": "#define portMAX_DELAY 0\n",
    "freertos/semphr.h": """
typedef int SemaphoreHandle_t;
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) { return 1; }
static inline void xSemaphoreTake(SemaphoreHandle_t lock, int timeout) { (void)lock; (void)timeout; }
static inline void xSemaphoreGive(SemaphoreHandle_t lock) { (void)lock; }
""",
    "lvgl.h": """
#pragma once
#include <stdint.h>
typedef struct { int32_t x1, y1, x2, y2; } lv_area_t;
typedef struct { unsigned magic, cf, flags, w, h, stride; } lv_image_header_t;
typedef struct { lv_image_header_t header; unsigned data_size; const uint8_t *data; } lv_image_dsc_t;
enum { LV_IMAGE_HEADER_MAGIC, LV_COLOR_FORMAT_RGB565, LV_IMAGE_FLAGS_MODIFIABLE };
""",
}


class ArcStateTests(unittest.TestCase):
    def test_state_scenes_and_boot_buttons(self):
        cc = shlex.split(os.environ.get("CC", "cc"))
        cxx = shlex.split(os.environ.get("CXX", "c++"))
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            for name, contents in HOST_HEADERS.items():
                header = build / name
                header.parent.mkdir(parents=True, exist_ok=True)
                header.write_text(contents, encoding="utf-8")
            # Compile the real static callbacks and parser without the ESP-IDF runtime.
            sources = {
                "main/arc_voice.c": ("parse_assistant_state",),
                "main/main.c": ("boot_button_short_cb", "boot_button_long_cb"),
            }
            definitions = []
            for path, names in sources.items():
                source = (ROOT / path).read_text(encoding="utf-8")
                for name in names:
                    definition = re.search(
                        rf"^static [^\n]+ {name}\([^\n]*\)\n\{{\n.*?^\}}$", source, re.MULTILINE | re.DOTALL,
                    )
                    self.assertIsNotNone(definition, f"Missing definition of {name} in {path}")
                    definitions.append(definition[0])
            (build / "boot_button_sources.inc").write_text("\n\n".join(definitions) + "\n", encoding="utf-8")
            flags = ["-Wall", "-Wextra", "-Werror", f"-I{build}", "-Imain"]
            state = build / "arc_state.o"
            executable = build / "test_arc_state"
            subprocess.run(
                [*cc, "-std=c11", *flags, "-c", "main/arc_state.c", "-o", state], check=True, cwd=ROOT,
            )
            subprocess.run(
                [
                    *cxx, "-std=c++17", *flags, "tests/test_arc_state.cpp", state,
                    "main/arc_gfx.cpp", "main/arc_filament.cpp", "-o", executable,
                ],
                check=True, cwd=ROOT,
            )
            subprocess.run([executable], check=True, cwd=ROOT)
