# Non-Volatile Storage

NVS stores binary values by case-sensitive key. For example, `gain`, `GAIN`
and `gain.` identify three independent values. The build selects either
files on the mounted volume or volatile RAM on boards such as QEMU MPS2.

**Upgrading file storage?** [Migrate legacy values](../cookbook/persist-nvs.md#migrate-legacy-files)
before starting the application. Reads and erases ignore the old directory.

## String contracts

Keys are nonempty ASCII `[A-Za-z0-9_.-]` without a leading dot. Invalid,
NUL-containing counted, or overlong keys return `InvalidParam` before effects.
`ove_nvs_key_max_len()` reports 63 bytes for RAM. File storage allows
96 bytes minus the unsuffixed directory prefix, slash and NUL (90 by default).
`OVE_NVS_KEY_BUFFER_SIZE` sizes the key staging buffer.
`ove_nvs_read_n`, `ove_nvs_write_n` and `ove_nvs_erase_n` accept counted keys;
binary values, size queries and missing-key erase semantics are unchanged.
Rust uses `nvs::write("volume", &[7])?` or single-pass checked
`nvs::write_fmt(format_args!("slot{slot}"), value)?`, without an app CStr or
allocator. Formatting/NUL/capacity failure is `InvalidParam` with no partial key.


## Architecture

```mermaid
graph LR
    APP["Application"] --> API["ove_nvs API"]
    API --> BE["Backend"]
    BE --> Files["FreeRTOS, NuttX, Zephyr<br/><small>files in /nvs.v2 via ove_fs</small>"]
    BE --> RAM["QEMU boards<br/><small>RAM table</small>"]

    style API fill:#48b,stroke:#333,color:#fff
```

## API Reference

| Function | Description |
|----------|-------------|
| `ove_nvs_init()` | Optional no-op when enabled. Does no mount or integrity checks. |
| `ove_nvs_deinit()` | Optional no-op. Leaves values and the mount unchanged. |
| `ove_nvs_read(key, buf, buf_len, &out_len)` | Read value by key; `out_len` gets the stored size. Pass `buf=NULL, buf_len=0` to query size only. |
| `ove_nvs_write(key, data, len)` | Write or update a key-value pair |
| `ove_nvs_erase(key)` | Delete a key-value pair; erasing a missing key succeeds |

## Usage

Serialize operations and mount changes. For file storage, check that
`ove_fs_mount()` succeeds before reading, writing or erasing. A mount failure
never switches the backend to RAM. File replacement is not atomic.

Reserve `OVE_NVS_FS_DIR` plus `.v2` exclusively for NVS. Choose a base without
a trailing slash and create any ancestors first. The first write creates the
directory. A missing directory behaves like a missing key on read and erase.
A regular file in its place returns `OVE_ERR_NOT_DIR`. Each filename encodes
the key as two uppercase hex digits per byte, so `gain` uses
`/nvs.v2/6761696E` by default. Allow up to 180 filename bytes for default keys.

<!-- ove:body -->
```c
/* Assume a successful mount for file storage. */
if (ove_nvs_init() != OVE_OK)
    return;

/* Write a setting */
uint8_t bypass = 1;
if (ove_nvs_write("bypass", &bypass, sizeof(bypass)) != OVE_OK)
    return;

/* Read it back */
uint8_t val = 0;
size_t out_len = 0;
if (ove_nvs_read("bypass", &val, sizeof(val), &out_len) == OVE_OK) {
    /* val == 1, out_len == 1 */
}

/* Delete */
if (ove_nvs_erase("bypass") != OVE_OK)
    OVE_LOG_WRN("could not erase \"bypass\"");
```

## Error Codes

| Code | Meaning |
|------|---------|
| `OVE_OK` | Success |
| `OVE_ERR_NOT_FOUND` | Key does not exist (returned by `ove_nvs_read`) |
| `OVE_ERR_INVALID_PARAM` | NULL key or invalid arguments |
| `OVE_ERR_NOT_SUPPORTED` | `CONFIG_OVE_NVS` not enabled |

## Kconfig

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_OVE_NVS` | `n` | Enable non-volatile key-value storage |

## Header

`ove/nvs.h`
