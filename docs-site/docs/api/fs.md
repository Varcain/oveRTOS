# Filesystem

The oveRTOS filesystem module maps POSIX-like file and directory operations onto the RTOS storage backend: FatFs on the SD card (FreeRTOS, Zephyr) or the NuttX VFS. `ove_fs_mount(NULL, NULL)` mounts the board's volume, and every path after that is relative to the volume root, so the same application code runs unchanged on all three engines.

## String contracts

Rust paths accept ordinary strings and byte slices, including non-UTF8
directory entry names. Private staging permits255 payload bytes; NUL is
`InvalidParam`, overflow is `NameTooLong`, before native effects. Both rename
buffers live through the native call. `File::open_fmt(format_args!(...), flags)`
formats once without an allocator or partial open. Mount/unmount use
`Option<&str>` with the same portable envelope, preserving `None` versus empty.
Typed `_cstr` methods retain native extensions. Close files/directories before
unmount; Rust unmount success means validation/dispatch because native C is void.


## Architecture

```mermaid
graph TD
    APP["Application Code"]
    API["ove_fs API<br/><small>ove/fs.h</small>"]
    CFG["CONFIG dispatch<br/><small>OVE_FS_O_* flags / path prefix</small>"]

    subgraph Backends
        FATFS["FatFS<br/><small>SD card / eMMC</small>"]
        LITTLEFS["LittleFS<br/><small>NOR/NAND flash</small>"]
        NUTTX["NuttX VFS<br/><small>/dev/mmcsd / mtdblock</small>"]
    end

    subgraph Hardware
        SPI["SPI / SDIO<br/><small>FreeRTOS / Zephyr</small>"]
        FLASH["SPI Flash<br/><small>FreeRTOS / Zephyr</small>"]
        HW_NUTTX["NuttX block driver"]
    end

    APP --> API --> CFG
    CFG --> FATFS --> SPI
    CFG --> LITTLEFS --> FLASH
    CFG --> NUTTX --> HW_NUTTX

    style APP fill:#4a9,stroke:#333,color:#fff
    style API fill:#48b,stroke:#333,color:#fff
    style CFG fill:#666,stroke:#333,color:#fff
```

## File Operations

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_fs_mount` | `(dev_path, mount_point) → int` | Mount the board's volume (`NULL, NULL`); non-NULL values are backend-native and not portable |
| `ove_fs_unmount` | `(mount_point) → void` | Unmount a previously mounted device; flush pending data |
| `ove_fs_open_init` | `(file, storage, path, flags) → int` | Open using caller-supplied static storage (no heap) |
| `ove_fs_close_deinit` | `(file) → int` | Close a statically-allocated file handle |
| `ove_fs_open` | `(file, path, flags) → int` | Open a file (heap or backend-managed allocation) |
| `ove_fs_close` | `(file) → int` | Close a file handle returned by `ove_fs_open` |
| `ove_fs_read` | `(file, buf, count, bytes_read) → int` | Read bytes from an open file |
| `ove_fs_write` | `(file, buf, count, bytes_written) → int` | Write bytes to an open file |
| `ove_fs_seek` | `(file, offset, whence) → int` | Reposition the file read/write offset |
| `ove_fs_tell` | `(file) → long` | Return the current file position. **Note**: unlike the other functions in this table, the return is the position itself (or `-1` on error), not an `OVE_OK`-style code. |
| `ove_fs_size` | `(file, out_size) → int` | Query the total size of an open file |
| `ove_fs_unlink` | `(path) → int` | Delete a file by path |
| `ove_fs_rename` | `(old_path, new_path) → int` | Rename a file or directory on the same volume |

All backends refuse to replace a distinct existing entry. An existing
directory at the destination also causes the rename to fail, even if it
is empty. Two paths can name the same entry, for example `/cfg` and
`/CFG` on FAT. The backend may accept or reject such a rename.
Do not rely on rollback after a media error.
Never move a directory into its own subtree, even through an alias.

## Directory Operations

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_fs_opendir_init` | `(dir, storage, path) → int` | Open a directory using caller-supplied static storage |
| `ove_fs_closedir_deinit` | `(dir) → int` | Close a statically-allocated directory handle |
| `ove_fs_opendir` | `(dir, path) → int` | Open a directory (heap or backend-managed allocation) |
| `ove_fs_readdir` | `(dir, entry) → int` | Read the next entry; returns `OVE_ERR_EOF` when exhausted |
| `ove_fs_closedir` | `(dir) → int` | Close a directory handle returned by `ove_fs_opendir` |

Each `ove_fs_readdir` call fills an `ove_dirent` structure:

<!-- ove:body -->
```c
struct ove_dirent {
    char         name[256]; /* null-terminated entry name (not full path) */
    unsigned int size;      /* file size in bytes; 0 for directories       */
    int          is_dir;    /* non-zero if the entry is a directory         */
};
```

## Open Flags

Flags are combined with bitwise OR and passed to `ove_fs_open` or `ove_fs_open_init`.

| Flag | Value | Description |
|------|-------|-------------|
| `OVE_FS_O_READ` | `0x01` | Open for reading |
| `OVE_FS_O_WRITE` | `0x02` | Open for writing |
| `OVE_FS_O_CREATE` | `0x04` | Create the file if it does not exist |
| `OVE_FS_O_APPEND` | `0x08` | Seek to end of file before each write |

## Seek Whence Constants

| Constant | Value | Description |
|----------|-------|-------------|
| `OVE_FS_SEEK_SET` | `0` | Seek relative to the beginning of the file |
| `OVE_FS_SEEK_CUR` | `1` | Seek relative to the current file position |
| `OVE_FS_SEEK_END` | `2` | Seek relative to the end of the file |

## Allocation Strategies

File and directory handles follow the same dual-allocation pattern used throughout oveRTOS.

**Static (zero-heap) — `open_init` / `close_deinit`:**

The caller declares an `ove_file_storage_t` (and, for directory iteration, `ove_dir_storage_t`) at file scope and passes it to `ove_fs_open_init` / `ove_fs_opendir_init`. No heap allocation is performed; the storage must remain valid for the lifetime of the open handle. Use this on targets where `CONFIG_OVE_ZERO_HEAP=y`.

<!-- ove:body -->
```c
static ove_file_storage_t file_storage;

ove_file_t f;
if (ove_fs_open_init(&f, &file_storage, "/sd/data.bin", OVE_FS_O_READ) != OVE_OK)
    return;
/* ... read ... */
ove_fs_close_deinit(f);
```

**Heap — `open` / `close`:**

Available when `OVE_HEAP_FS` is defined (i.e. `CONFIG_OVE_ZERO_HEAP` is not set). The backend allocates the handle from the RTOS heap.

<!-- ove:body -->
```c
ove_file_t f;
if (ove_fs_open(&f, "/sd/data.bin", OVE_FS_O_READ) != OVE_OK)
    return;
/* ... read ... */
ove_fs_close(f);
```

Both `ove_fs_opendir` / `ove_fs_closedir` and `ove_fs_opendir_init` / `ove_fs_closedir_deinit` follow the same pattern for directories.

## C++ file and directory ownership

`ove::File` and `ove::Dir` in `<ove/fs.hpp>` each own one handle. They use
the C convenience functions, which require backend-provided handle
pools in zero-heap builds. In either mode, `open()` on an open object returns
`ove::Error::Busy` before checking arguments or calling the backend.
The original handle and position stay unchanged. Call `close()` before
opening another path on the same object.

Default-constructed, closed and moved-from objects are empty. You can
call `open()` on them, and `close()` does nothing. On an empty file,
`tell()` returns `-1` and `read()`, `write()`, `seek()`, `size()`,
`truncate()` and `sync()` return `ove::Error::InvalidParam`. An empty
directory returns the same error from `readdir()`.

Move assignment closes the destination's previous handle before taking
the source handle. Explicit and automatic close both discard backend
errors and clear the handle even if close fails.

## Example: Reading a WAV File from SD Card

<!-- ove:body -->
```c
#include "ove/ove.h"

/* Mount the board's volume (the SD card on the STM32F746 Discovery) */
if (ove_fs_mount(NULL, NULL) != OVE_OK)
    return;

ove_file_t f;
if (ove_fs_open(&f, "/sample.wav", OVE_FS_O_READ) != OVE_OK) {
    OVE_LOG_ERR("Failed to open WAV file");
    ove_fs_unmount(NULL);
    return;
}

/* Read the WAV header (44 bytes) and the file size */
uint8_t header[44];
size_t nr = 0;
size_t file_size = 0;
if (ove_fs_read(f, header, sizeof(header), &nr) != OVE_OK || nr != sizeof(header) ||
    ove_fs_size(f, &file_size) != OVE_OK || file_size < sizeof(header)) {
    OVE_LOG_ERR("Not a WAV file");
    file_size = sizeof(header); /* skip the loop below */
}
size_t audio_len = file_size - sizeof(header);

/* Stream audio data in 512-byte chunks */
uint8_t chunk[512];
while (audio_len > 0) {
    size_t to_read = audio_len < sizeof(chunk) ? audio_len : sizeof(chunk);
    if (ove_fs_read(f, chunk, to_read, &nr) != OVE_OK || nr == 0)
        break; /* I/O error, or the file is shorter than its size said */
    /* feed nr bytes of PCM to the audio graph ... */
    audio_len -= nr;
}

ove_fs_close(f);
ove_fs_unmount(NULL);
```

## Kconfig Options

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_OVE_FS` | `n` | Enable the filesystem abstraction layer |
| `CONFIG_OVE_FS_MAX_OPEN_FILES` | `4` | Required concurrent caller-owned native file handles; backends use it to size fixed per-open resources where necessary |

`CONFIG_OVE_FS_MAX_OPEN_FILES` does not enlarge the optional four-entry
`ove_fs_open()` convenience pool. Applications that need the configured
capacity provide one `ove_file_storage_t` per handle and use
`ove_fs_open_init()` / `ove_fs_close_deinit()`.

## Header

| Header | Contents |
|--------|----------|
| `ove/fs.h` | Mount/unmount, file handle types, open flags, seek constants, all file and directory operations |
