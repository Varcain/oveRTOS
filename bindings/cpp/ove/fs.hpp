/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file fs.hpp
 * @brief RAII file and directory handles with VFS operations
 */

#pragma once

#ifdef CONFIG_OVE_FS

#include <ove/fs.h>
#include <ove/types.hpp>
#include <ove/error.hpp>

namespace ove
{

/**
 * @namespace ove::fs
 * @brief Thin C++ wrappers around the oveRTOS filesystem utility functions.
 *
 * Available when `CONFIG_OVE_FS` is enabled.  File and directory I/O is
 * handled by the `File` and `Dir` RAII classes below.
 */
namespace fs
{

/**
 * @brief Mounts the board's storage volume.
 *
 * Pass `nullptr` for both to mount the board's volume: the only form that
 * means the same on every engine. Non-null values are backend-native names
 * (see `ove_fs_mount()`). File paths are relative to the mounted volume.
 * @param[in] dev_path    Native storage device, or `nullptr`.
 * @param[in] mount_point Native mount path, or `nullptr`.
 * @return Empty `Result<void>` on success; `unexpected`
 *         @ref Error on failure.
 */
[[nodiscard]] inline Result<void> mount(const char *dev_path, const char *mount_point) noexcept
{
	return from_rc(ove_fs_mount(dev_path, mount_point));
}

/**
 * @brief Unmounts a previously mounted filesystem.
 * @param[in] mount_point The mount point passed to `mount()` (`nullptr` for the
 *                        board's volume).
 */
inline void unmount(const char *mount_point)
{
	ove_fs_unmount(mount_point);
}

/**
 * @brief Deletes a file from the filesystem.
 * @param[in] path Absolute path to the file.
 * @return Empty `Result<void>` on success; `unexpected`
 *         @ref Error on failure (`Error::NotFound`, …).
 */
[[nodiscard]] inline Result<void> unlink(const char *path) noexcept
{
	return from_rc(ove_fs_unlink(path));
}

/**
 * @brief Renames or moves a file or directory.
 *
 * Use a destination on the same mounted volume. All backends refuse to
 * replace a distinct existing entry, including a directory. If both paths
 * name the same entry, the backend may accept or reject the rename.
 * Do not rely on rollback after a media error.
 * Never move a directory into its own subtree, even through an alias.
 *
 * @param[in] old_path Current path of the file or directory.
 * @param[in] new_path Desired new path.
 * @return Empty `Result<void>` on success; `unexpected`
 *         @ref Error on failure.
 */
[[nodiscard]] inline Result<void> rename(const char *old_path, const char *new_path) noexcept
{
	return from_rc(ove_fs_rename(old_path, new_path));
}

/** @brief Query portable metadata for a path. */
[[nodiscard]] inline Result<struct ove_fs_stat> stat(const char *path) noexcept
{
	struct ove_fs_stat value = {};
	return from_rc(ove_fs_stat(path, &value), value);
}

/** @brief Create a directory. */
[[nodiscard]] inline Result<void> mkdir(const char *path) noexcept
{
	return from_rc(ove_fs_mkdir(path));
}

/** @brief Remove an empty directory. */
[[nodiscard]] inline Result<void> rmdir(const char *path) noexcept
{
	return from_rc(ove_fs_rmdir(path));
}

} /* namespace fs */

/**
 * @class File
 * @brief RAII wrapper around an oveRTOS file handle.
 *
 * The file is opened explicitly via `open()` and closed either by calling
 * `close()` or automatically by the destructor.  If the object is destroyed
 * with an open file, the destructor calls `close()`.
 *
 * A default-constructed, closed or moved-from file can be opened again.
 * Until then, `tell()` returns -1 and other file I/O returns
 * `Error::InvalidParam` without calling the backend.
 *
 * @note Non-copyable; movable.
 */
class File
{
      public:
	/**
	 * @brief Constructs a File object with no open file (invalid state).
	 */
	File() : handle_(nullptr)
	{
	}

	/**
	 * @brief Destroys the file object, closing the file if it is still open.
	 */
	~File() noexcept
	{
		close();
	}

	File(const File &) = delete;
	File &operator=(const File &) = delete;

	/**
	 * @brief Move constructor — transfers ownership of the file handle.
	 * @param other The source; its handle is set to null after the move.
	 */
	File(File &&other) noexcept : handle_(other.handle_)
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — closes the current file and takes ownership.
	 * @param other The source; its handle is set to null after the move.
	 * @return Reference to this object.
	 */
	File &operator=(File &&other) noexcept
	{
		if (this != &other) {
			close();
			handle_ = other.handle_;
			other.handle_ = nullptr;
		}
		return *this;
	}

	/**
	 * @brief Opens a file at the specified path.
	 * An open file returns `Error::Busy` before argument validation
	 * and keeps its handle and position. Call `close()` before retrying.
	 * @param[in] path  Absolute path to the file.
	 * @param[in] flags Open flags (e.g., read-only, write, create).
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure.
	 */
	[[nodiscard]] Result<void> open(const char *path, int flags) noexcept
	{
		if (handle_)
			return std::unexpected(Error::Busy);
		return from_rc(ove_fs_open(&handle_, path, flags));
	}

	/**
	 * @brief Closes the file and invalidates the handle.
	 *
	 * Does nothing on an empty file. Otherwise discards the backend
	 * result and clears the handle even if close fails.
	 */
	void close() noexcept
	{
		if (handle_) {
			(void)ove_fs_close(handle_);
			handle_ = nullptr;
		}
	}

	/**
	 * @brief Reads bytes from the file at the current position.
	 * @param[out] buf   Buffer to receive the read data.
	 * @param[in]  count Maximum number of bytes to read.
	 * @return On success, the number of bytes actually read (may be
	 *         less than @p count near end-of-file).  On failure, an
	 *         `unexpected` @ref Error.
	 */
	[[nodiscard]] Result<size_t> read(void *buf, size_t count) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		size_t bytes_read = 0;
		const int rc = ove_fs_read(handle_, buf, count, &bytes_read);
		return from_rc(rc, bytes_read);
	}

	/**
	 * @brief Writes bytes to the file at the current position.
	 * @param[in] buf   Pointer to the data to write.
	 * @param[in] count Number of bytes to write.
	 * @return On success, the number of bytes actually written.  On
	 *         failure, an `unexpected` @ref Error.
	 */
	[[nodiscard]] Result<size_t> write(const void *buf, size_t count) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		size_t bytes_written = 0;
		const int rc = ove_fs_write(handle_, buf, count, &bytes_written);
		return from_rc(rc, bytes_written);
	}

	/**
	 * @brief Repositions the file offset.
	 * @param[in] offset Byte offset relative to `whence`.
	 * @param[in] whence Seek origin (`SEEK_SET`, `SEEK_CUR`, or `SEEK_END`).
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure.
	 */
	[[nodiscard]] Result<void> seek(long offset, int whence) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		return from_rc(ove_fs_seek(handle_, offset, whence));
	}

	/**
	 * @brief Returns the current file offset.
	 * @return The current byte offset from the start of the file, or -1 on error.
	 */
	long tell()
	{
		return handle_ ? ove_fs_tell(handle_) : -1;
	}

	/**
	 * @brief Returns the size of the file.
	 * @return On success, the file size in bytes.  On failure, an
	 *         `unexpected` @ref Error.
	 */
	[[nodiscard]] Result<size_t> size() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		size_t out_size = 0;
		const int rc = ove_fs_size(handle_, &out_size);
		return from_rc(rc, out_size);
	}

	/** @brief Resize the open file. */
	[[nodiscard]] Result<void> truncate(uint64_t length) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		return from_rc(ove_fs_truncate(handle_, length));
	}

	/** @brief Flush buffered data and metadata to storage. */
	[[nodiscard]] Result<void> sync() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		return from_rc(ove_fs_sync(handle_));
	}

	/**
	 * @brief Returns `true` if the file handle is valid (file is open).
	 * @return `true` when a file has been successfully opened.
	 */
	bool valid() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS file handle.
	 * @return The opaque `ove_file_t` handle.
	 */
	ove_file_t handle() const
	{
		return handle_;
	}

      private:
	ove_file_t handle_ = nullptr;
};

/**
 * @class Dir
 * @brief RAII wrapper around an oveRTOS directory handle.
 *
 * The directory is opened explicitly via `open()` and closed either by
 * calling `close()` or automatically by the destructor.
 *
 * A default-constructed, closed or moved-from directory can be opened
 * again. Until then, `readdir()` returns `Error::InvalidParam` without
 * calling the backend.
 *
 * @note Non-copyable; movable.
 */
class Dir
{
      public:
	/**
	 * @brief Constructs a Dir object with no open directory (invalid state).
	 */
	Dir() : handle_(nullptr)
	{
	}

	/**
	 * @brief Destroys the Dir object, closing the directory if it is still open.
	 */
	~Dir() noexcept
	{
		close();
	}

	Dir(const Dir &) = delete;
	Dir &operator=(const Dir &) = delete;

	/**
	 * @brief Move constructor — transfers ownership of the directory handle.
	 * @param other The source; its handle is set to null after the move.
	 */
	Dir(Dir &&other) noexcept : handle_(other.handle_)
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — closes the current directory and takes ownership.
	 * @param other The source; its handle is set to null after the move.
	 * @return Reference to this object.
	 */
	Dir &operator=(Dir &&other) noexcept
	{
		if (this != &other) {
			close();
			handle_ = other.handle_;
			other.handle_ = nullptr;
		}
		return *this;
	}

	/**
	 * @brief Opens a directory at the specified path.
	 * An open directory returns `Error::Busy` before argument validation
	 * and keeps its handle and position. Call `close()` before retrying.
	 * @param[in] path Absolute path to the directory.
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure.
	 */
	[[nodiscard]] Result<void> open(const char *path) noexcept
	{
		if (handle_)
			return std::unexpected(Error::Busy);
		return from_rc(ove_fs_opendir(&handle_, path));
	}

	/**
	 * @brief Closes the directory and invalidates the handle.
	 *
	 * Safe to call on an already-closed directory (no-op).  Matches
	 * @ref File::close — backend errors are discarded.
	 */
	void close() noexcept
	{
		if (handle_) {
			(void)ove_fs_closedir(handle_);
			handle_ = nullptr;
		}
	}

	/**
	 * @brief Reads the next entry from the directory.
	 *
	 * @param[out] entry Pointer to a dirent struct to receive the entry data.
	 * @return `true` if an entry was read into @p entry; `false` at
	 *         end-of-directory.  On error, returns `unexpected` with the
	 *         corresponding @ref Error variant.
	 */
	[[nodiscard]] Result<bool> readdir(struct ove_dirent *entry) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		const int rc = ove_fs_readdir(handle_, entry);
		if (rc == OVE_OK)
			return true;
		if (rc == OVE_ERR_EOF)
			return false;
		return std::unexpected{static_cast<Error>(rc)};
	}

	/**
	 * @brief Returns `true` if the directory handle is valid.
	 * @return `true` when a directory has been successfully opened.
	 */
	bool valid() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS directory handle.
	 * @return The opaque `ove_dir_t` handle.
	 */
	ove_dir_t handle() const
	{
		return handle_;
	}

      private:
	ove_dir_t handle_ = nullptr;
};

} /* namespace ove */

#endif /* CONFIG_OVE_FS */
