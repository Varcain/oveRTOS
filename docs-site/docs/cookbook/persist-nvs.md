# Persist a value across reboots

**Pattern** — keep a small piece of state (counter, last-used setting, calibration value) across power cycles using `ove_nvs`, a key-value store backed by board-specific non-volatile storage.

**What to enable** (in your `app.yaml`'s `defconfig:` list):

```yaml
defconfig:
  - CONFIG_OVE_CONSOLE=y
  - CONFIG_OVE_LOG=y
  - CONFIG_OVE_LOG_LEVEL_INF=y
  - CONFIG_OVE_NVS=y
```

The storage calls block (an SD card read, a file write), so they run in a thread. On FreeRTOS `ove_main()` runs before the scheduler starts, and a blocking call there crashes; NuttX and Zephyr happen to tolerate it.

FreeRTOS, NuttX and Zephyr use the same case-sensitive keys. File storage
uses `/nvs.v2` on the mounted volume. Serialize access and mount changes.
QEMU MPS2-AN500 and AN521 use volatile RAM. Omit the mount call there.

## Migrate legacy files

1. Stop writers and back up the volume. Keep the original `/nvs` files.
   Reserve the new sibling `/nvs.v2` for NVS alone. Adjust both names if
   you configured a different base directory.
2. Inventory the actual legacy files and match them to known application
   keys. Resolve ambiguous case or trailing dots manually. FAT may have
   merged spellings. Overwritten values require an independent backup.
3. After a successful mount, read each chosen legacy file directly through
   the filesystem. Use `ove_nvs_write` with the exact key and binary payload,
   including any zero bytes. Check every result. Verify the full length and
   contents with `ove_nvs_read` before switching the application to v2.
   No NVS operation automatically imports, updates or erases legacy entries.

## Code — boot counter

```c
#include "ove/ove.h"
#include "ove/nvs.h"
#include "ove/log.h"

#define KEY_BOOT_COUNT  "boot_count"

static void boot_counter(void *arg)
{
    (void)arg;
    int rc = ove_fs_mount(NULL, NULL);
    if (rc != OVE_OK) {
        OVE_LOG_ERR("mount failed (%d)", rc);
        return;
    }
    if (ove_nvs_init() != OVE_OK)
        return;

    uint32_t boots = 0;
    size_t len = 0;

    rc = ove_nvs_read(KEY_BOOT_COUNT, &boots, sizeof(boots), &len);
    if (rc == OVE_OK && len == sizeof(boots)) {
        OVE_LOG_INF("boot #%u (resumed)", (unsigned)boots);
    } else if (rc == OVE_ERR_NOT_FOUND) {
        OVE_LOG_INF("first boot");
    } else {
        OVE_LOG_ERR("cannot read a valid boot count");
        return;
    }

    boots++;
    if (ove_nvs_write(KEY_BOOT_COUNT, &boots, sizeof(boots)) != OVE_OK) {
        OVE_LOG_ERR("failed to persist boot count");
    }
}

void ove_main(void)
{
    static ove_thread_t counter;
    if (ove_thread_create(&counter, "boot_counter", boot_counter, NULL,
                          OVE_PRIO_NORMAL, 4096) != OVE_OK)
        return;
    ove_run();
}
```

Run it three times — log lines walk `first boot`, `boot #1 (resumed)`, `boot #2 (resumed)`.

## Larger values: a calibration struct

Call `load_calib()` from a thread too, after a successful mount on file-backed targets.

```c
typedef struct {
    int16_t offset_mv;
    float   gain;
    uint32_t version;   /* bump when layout changes */
} calib_t;

#define KEY_CALIB     "calib"
#define CALIB_VERSION 2

static calib_t defaults = { .offset_mv = 0, .gain = 1.0f,
                            .version = CALIB_VERSION };

static void load_calib(calib_t *out)
{
    size_t len = 0;
    int rc = ove_nvs_read(KEY_CALIB, out, sizeof(*out), &len);

    if (rc != OVE_OK && rc != OVE_ERR_NOT_FOUND) {
        OVE_LOG_ERR("calibration read failed (%d)", rc);
        *out = defaults;
        return;
    }
    if (rc == OVE_ERR_NOT_FOUND || len != sizeof(*out) || out->version != CALIB_VERSION) {
        OVE_LOG_WRN("calibration missing or stale, using defaults");
        *out = defaults;
        if (ove_nvs_write(KEY_CALIB, out, sizeof(*out)) != OVE_OK)
            OVE_LOG_WRN("could not store the default calibration");
    }
}
```

The `version` field is the migration handle: when you change the struct layout, bump the constant and the old entry triggers the fallback rewrite path. `len` is the stored size even when it exceeds the buffer, so a value written by an older, larger layout is caught too; `ove_nvs_read(key, NULL, 0, &len)` asks for the size alone.

## What NOT to store in NVS

- **Frequently-changing data** — every `ove_nvs_write` rewrites an SD-card file, and cards wear out. Use NVS for occasional writes, not 100 Hz log lines.
- **Secrets** — flash and SD cards are readable with a debug probe or a card reader. Encrypt before storing if confidentiality matters.

## Where else in the tree

- [API: Non-Volatile Storage](../api/nvs.md) — full API surface
