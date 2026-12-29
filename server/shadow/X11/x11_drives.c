/* FreeRDP X11 Shadow: client drives via RDPDR and FUSE 3.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define FUSE_USE_VERSION 31
#include <fuse.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/fs.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <winpr/file.h>
#include <winpr/nt.h>
#include <winpr/string.h>
#include <winpr/sysinfo.h>
#include <freerdp/log.h>
#include <freerdp/server/rdpdr.h>
#include "x11_drives.h"
#include "../shadow_encoder.h"
#include "../shadow_media.h"

#define TAG SERVER_TAG("shadow.x11.drives")
#define MAX_DIRECTORY_ENTRIES 16384
#define MAX_IO_SIZE (128 * 1024)

typedef struct
{
	UINT32 id;
	UINT32 generation;
	char name[24];
} Drive;

typedef struct
{
	char name[NAME_MAX + 1];
	mode_t mode;
	off_t size;
	blkcnt_t blocks;
	time_t mtime;
} Entry;

/* fuse_loop serializes filesystem requests. The channel thread delivers device
 * changes and asynchronous completions under the same lock. Only one request
 * can be outstanding. No callback points into a FUSE caller's stack. */
struct x11_drives
{
	RdpdrServerContext* channel;
	ShadowDeviceMetrics* metrics;
	struct fuse* fs;
	char mountpath[PATH_MAX];
	char linkpath[PATH_MAX];
	int linkfd;
	pthread_t thread;
	BOOL writable;
	BOOL mounted;
	BOOL running;
	pthread_mutex_t lock;
	pthread_cond_t changed;
	BOOL stopped;
	BOOL complete;
	int result;
	UINT32 fileId;
	UINT32 ioLimit;
	char data[MAX_IO_SIZE];

	UINT32 generation;
	Drive drives[32];
	/* RDPDR provides attributes in directory listings. Cache one listing to
	 * avoid an additional directory scan for every stat after readdir. */
	UINT32 cachedDrive;
	char directory[PATH_MAX];
	UINT64 expires;
	BOOL hasChildren;
	size_t count;
	size_t capacity;
	Entry* entries;
};

static UINT drive_created(RdpdrServerContext* channel, const RdpdrDevice* device)
{
	x11Drives* d = channel->data;
	UINT rc = ERROR_NOT_ENOUGH_MEMORY;
	pthread_mutex_lock(&d->lock);
	for (size_t i = 0; i < ARRAYSIZE(d->drives); i++)
	{
		Drive* drive = &d->drives[i];
		if (drive->generation)
			continue;
		char label[9] = { 0 };
		for (size_t j = 0; j < sizeof(device->PreferredDosName); j++)
		{
			const char c = device->PreferredDosName[j];
			if (!c)
				break;
			label[j] = ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
			               ? c
			               : '_';
		}
		drive->id = device->DeviceId;
		drive->generation = ++d->generation;
		shadow_device_adjust(&d->metrics->gauges[SD_DRIVES], 1);
		snprintf(drive->name, sizeof(drive->name), "%s-%" PRIu32, label[0] ? label : "drive",
		         drive->id);
		rc = CHANNEL_RC_OK;
		break;
	}
	pthread_mutex_unlock(&d->lock);
	return rc;
}

static UINT drive_deleted(RdpdrServerContext* channel, UINT32 id)
{
	x11Drives* d = channel->data;
	pthread_mutex_lock(&d->lock);
	for (size_t i = 0; i < ARRAYSIZE(d->drives); i++)
	{
		Drive* drive = &d->drives[i];
		if (drive->generation && drive->id == id)
		{
			drive->generation = 0;
			shadow_device_adjust(&d->metrics->gauges[SD_DRIVES], -1);
		}
	}
	pthread_mutex_unlock(&d->lock);
	return CHANNEL_RC_OK;
}

static int status_error(UINT32 status)
{
	switch (status)
	{
		case (UINT32)STATUS_SUCCESS:
			return 0;
		case (UINT32)STATUS_OBJECT_NAME_NOT_FOUND:
		case (UINT32)STATUS_OBJECT_PATH_NOT_FOUND:
		case (UINT32)STATUS_NO_SUCH_FILE:
			return -ENOENT;
		case (UINT32)STATUS_ACCESS_DENIED:
			return -EACCES;
		case (UINT32)STATUS_OBJECT_NAME_COLLISION:
			return -EEXIST;
		case (UINT32)STATUS_DIRECTORY_NOT_EMPTY:
			return -ENOTEMPTY;
		case (UINT32)STATUS_MEDIA_WRITE_PROTECTED:
			return -EROFS;
		case (UINT32)STATUS_SHARING_VIOLATION:
			return -EBUSY;
		case (UINT32)STATUS_DISK_FULL:
			return -ENOSPC;
		case (UINT32)STATUS_NOT_A_DIRECTORY:
			return -ENOTDIR;
		case (UINT32)STATUS_FILE_IS_A_DIRECTORY:
			return -EISDIR;
		default:
			return -EIO;
	}
}

static void finish(x11Drives* d, int result)
{
	d->result = result;
	d->complete = TRUE;
	pthread_cond_signal(&d->changed);
}

/* Called with lock held. A timeout permanently retires this connection's
 * mount so that a late completion cannot be mistaken for the next reply. */
static int wait_reply(x11Drives* d, UINT rc, const Drive* drive)
{
	if (rc != CHANNEL_RC_OK)
		return -EIO;
	const UINT32 generation = drive->generation;
	/* Bound both the time between replies and the total listing time. */
	struct timespec deadline = { 0 };
	clock_gettime(CLOCK_MONOTONIC, &deadline);
	deadline.tv_sec += 120;
	while (!d->complete && !d->stopped)
	{
		struct timespec until = { 0 };
		clock_gettime(CLOCK_MONOTONIC, &until);
		until.tv_sec += 20;
		if (until.tv_sec >= deadline.tv_sec)
			until = deadline;
		const int err = pthread_cond_timedwait(&d->changed, &d->lock, &until);
		if (err && !d->complete)
		{
			d->stopped = TRUE;
			WLog_WARN(TAG, "Drive response failed (%d), reconnect to remount", err);
			return -err;
		}
	}
	d->complete = FALSE;
	if (d->stopped || generation != drive->generation)
		return -ENODEV;
	return d->result;
}

static void opened(RdpdrServerContext* channel, void* opaque, UINT32 status, UINT32 device,
                   UINT32 file)
{
	x11Drives* d = opaque;
	(void)channel;
	(void)device;
	pthread_mutex_lock(&d->lock);
	d->fileId = file;
	finish(d, status_error(status));
	pthread_mutex_unlock(&d->lock);
}

static void completed(RdpdrServerContext* channel, void* opaque, UINT32 status)
{
	x11Drives* d = opaque;
	(void)channel;
	pthread_mutex_lock(&d->lock);
	finish(d, status_error(status));
	pthread_mutex_unlock(&d->lock);
}

static void received(RdpdrServerContext* channel, void* opaque, UINT32 status, const char* buf,
                     UINT32 len)
{
	x11Drives* d = opaque;
	(void)channel;
	pthread_mutex_lock(&d->lock);
	int rc = status_error(status);
	if (status == STATUS_SUCCESS)
	{
		if (len > d->ioLimit || (len && !buf))
			rc = -EIO;
		else if (len)
		{
			memcpy(d->data, buf, len);
			rc = (int)len;
		}
	}
	else if (status == (UINT32)STATUS_END_OF_FILE)
		rc = 0;
	finish(d, rc);
	pthread_mutex_unlock(&d->lock);
}

static void written(RdpdrServerContext* channel, void* opaque, UINT32 status, UINT32 length)
{
	x11Drives* d = opaque;
	(void)channel;
	pthread_mutex_lock(&d->lock);
	int rc = status_error(status);
	if (rc == 0)
		rc = (length > 0 && length <= d->ioLimit) ? (int)length : -EIO;
	finish(d, rc);
	pthread_mutex_unlock(&d->lock);
}

static int add_entry(x11Drives* d, const FILE_DIRECTORY_INFORMATION* info)
{
	/* Even names we cannot expose must count for rmdir. */
	const BOOL hadChildren = d->hasChildren;
	d->hasChildren = TRUE;
	if (info->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
		return 0;
#if defined(WITH_WCHAR_FILE_DIRECTORY_INFORMATION)
	char name[NAME_MAX + 1] = { 0 };
	const size_t len = _wcsnlen(info->FileName, ARRAYSIZE(info->FileName));
	if (!len || len == ARRAYSIZE(info->FileName) ||
	    ConvertWCharNToUtf8(info->FileName, len, name, sizeof(name)) <= 0)
		return 0;
#else
	const char* name = info->FileName;
#endif
	const size_t length = strnlen(name, NAME_MAX + 1);
	if (!strcmp(name, ".") || !strcmp(name, ".."))
	{
		d->hasChildren = hadChildren;
		return 0;
	}
	if (!length || length > NAME_MAX || strpbrk(name, "/\\:"))
		return 0;

	if (d->count == d->capacity)
	{
		if (d->count >= MAX_DIRECTORY_ENTRIES)
			return -EOVERFLOW;
		const size_t size = d->capacity ? 2 * d->capacity : 64;
		Entry* tmp = realloc(d->entries, size * sizeof(Entry));
		if (!tmp)
			return -ENOMEM;
		d->entries = tmp;
		d->capacity = size;
	}
	Entry* entry = &d->entries[d->count++];
	memcpy(entry->name, name, length + 1);
	entry->mode =
	    (info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? S_IFDIR | 0500 : S_IFREG | 0400;
	if (d->writable && !(info->FileAttributes & FILE_ATTRIBUTE_READONLY))
		entry->mode |= S_IWUSR;
	entry->size = info->EndOfFile.QuadPart > 0 ? info->EndOfFile.QuadPart : 0;
	/* Some clients omit AllocationSize. Reporting zero allocated blocks
	 * for all files misidentifies nonempty data as entirely sparse. */
	const INT64 allocated =
	    info->AllocationSize.QuadPart > 0 ? info->AllocationSize.QuadPart : entry->size;
	entry->blocks = allocated / 512 + (allocated % 512 != 0);
	entry->mtime = (time_t)(info->LastWriteTime.QuadPart / 10000000 - INT64_C(11644473600));
	return 0;
}

static void listed(RdpdrServerContext* channel, void* opaque, UINT32 status,
                   FILE_DIRECTORY_INFORMATION* info)
{
	x11Drives* d = opaque;
	(void)channel;
	pthread_mutex_lock(&d->lock);
	if (status == STATUS_SUCCESS)
	{
		if (info && !d->result && !d->stopped)
			d->result = add_entry(d, info);
		pthread_cond_signal(&d->changed);
	}
	else
		finish(d, status == (UINT32)STATUS_NO_MORE_FILES ? d->result : status_error(status));
	pthread_mutex_unlock(&d->lock);
}

static int list_directory(x11Drives* d, const Drive* drive, const char* path)
{
	if (drive->generation == d->cachedDrive && GetTickCount64() < d->expires &&
	    !strcmp(path, d->directory))
		return 0;
	if (strlen(path) >= sizeof(d->directory))
		return -ENAMETOOLONG;
	d->cachedDrive = 0;
	d->count = 0;
	d->hasChildren = FALSE;
	d->result = 0;
	const int rc =
	    wait_reply(d, d->channel->DriveQueryDirectory(d->channel, d, drive->id, path), drive);
	if (rc == 0)
	{
		d->cachedDrive = drive->generation;
		memcpy(d->directory, path, strlen(path) + 1);
		d->expires = GetTickCount64() + 3000;
	}
	return rc;
}

static Drive* resolve(x11Drives* d, const char** path)
{
	const char* name = *path + 1;
	const size_t len = strcspn(name, "/");
	*path = name + len;
	/* Never interpret a client path as a device or parent path. The
	 * RDPDR API translates forward slashes into Windows separators. */
	if (strpbrk(*path, "\\:"))
		return NULL;
	for (const char* part = *path; *part;)
	{
		part++;
		const size_t n = strcspn(part, "/");
		if (!n || n > NAME_MAX || (n == 1 && *part == '.') || (n == 2 && !memcmp(part, "..", 2)))
			return NULL;
		part += n;
	}
	for (size_t i = 0; i < ARRAYSIZE(d->drives); i++)
	{
		Drive* drive = &d->drives[i];
		if (drive->generation && strlen(drive->name) == len && !memcmp(name, drive->name, len))
			return drive;
	}
	return NULL;
}

static int lookup(x11Drives* d, const Drive* drive, const char* path, struct stat* st)
{
	char parent[PATH_MAX];
	const char* last = strrchr(path, '/');
	if (!last)
		return -ENOENT;
	const size_t len = (size_t)(last - path);
	if (len >= sizeof(parent))
		return -ENAMETOOLONG;
	memcpy(parent, path, len);
	parent[len] = 0;
	const int rc = list_directory(d, drive, parent);
	if (rc)
		return rc;
	for (size_t i = 0; i < d->count; i++)
	{
		const Entry* entry = &d->entries[i];
		if (strcmp(entry->name, last + 1))
			continue;
		st->st_mode = entry->mode;
		st->st_size = entry->size;
		st->st_blocks = entry->blocks;
		st->st_mtime = entry->mtime;
		st->st_nlink = S_ISDIR(entry->mode) ? 2 : 1;
		return 0;
	}
	return -ENOENT;
}

static int fs_getattr(const char* path, struct stat* st, struct fuse_file_info* fi)
{
	x11Drives* d = fuse_get_context()->private_data;
	(void)fi;
	memset(st, 0, sizeof(*st));
	st->st_uid = getuid();
	st->st_gid = getgid();
	st->st_mode = S_IFDIR | 0500;
	st->st_nlink = 2;
	if (!strcmp(path, "/"))
		return 0;
	pthread_mutex_lock(&d->lock);
	const Drive* drive = resolve(d, &path);
	int rc = 0;
	if (d->stopped || !drive)
		rc = -ENOENT;
	else if (*path)
		rc = lookup(d, drive, path, st);
	else if (d->writable)
		st->st_mode |= S_IWUSR;
	pthread_mutex_unlock(&d->lock);
	return rc;
}

static int fs_readdir(const char* path, void* buf, fuse_fill_dir_t fill, off_t offset,
                      struct fuse_file_info* fi, enum fuse_readdir_flags flags)
{
	x11Drives* d = fuse_get_context()->private_data;
	(void)offset;
	(void)fi;
	(void)flags;
	fill(buf, ".", NULL, 0, 0);
	fill(buf, "..", NULL, 0, 0);
	int rc = 0;
	pthread_mutex_lock(&d->lock);
	if (d->stopped)
		rc = -ENODEV;
	else if (!strcmp(path, "/"))
	{
		for (size_t i = 0; i < ARRAYSIZE(d->drives); i++)
		{
			if (d->drives[i].generation && fill(buf, d->drives[i].name, NULL, 0, 0))
				break;
		}
	}
	else
	{
		const Drive* drive = resolve(d, &path);
		rc = drive ? list_directory(d, drive, path) : -ENOENT;
		if (rc == 0)
		{
			for (size_t i = 0; i < d->count; i++)
			{
				if (fill(buf, d->entries[i].name, NULL, 0, 0))
					break;
			}
		}
	}
	pthread_mutex_unlock(&d->lock);
	return rc;
}

static int open_file(const char* path, struct fuse_file_info* fi, BOOL create)
{
	x11Drives* d = fuse_get_context()->private_data;
	const int access = fi->flags & O_ACCMODE;
	const BOOL write = access != O_RDONLY;
	if (!d->writable && (write || create || (fi->flags & O_TRUNC)))
		return -EROFS;
	pthread_mutex_lock(&d->lock);
	const Drive* drive = resolve(d, &path);
	int rc = -ENODEV;
	if (!d->stopped && drive && *path)
	{
		struct stat st = { 0 };
		if (create)
			d->cachedDrive = 0;
		rc = lookup(d, drive, path, &st);
		if (create)
			rc = (rc == -ENOENT) ? 0 : (rc ? rc : -EEXIST);
		else if (rc == 0 && !S_ISREG(st.st_mode))
			rc = -EISDIR;
		if (rc == 0)
		{
			UINT32 desired = (access == O_WRONLY) ? 0 : FILE_READ_DATA;
			if (write || create || (fi->flags & O_TRUNC))
				desired |= FILE_WRITE_DATA;
			const UINT32 disposition =
			    create ? FILE_CREATE : ((fi->flags & O_TRUNC) ? FILE_OVERWRITE : FILE_OPEN);
			rc = wait_reply(
			    d, d->channel->DriveOpenFile(d->channel, d, drive->id, path, desired, disposition),
			    drive);
			if (create || (fi->flags & O_TRUNC))
				d->cachedDrive = 0;
		}
		if (rc == 0)
			fi->fh = ((UINT64)drive->generation << 32) | d->fileId;
	}
	pthread_mutex_unlock(&d->lock);
	return rc;
}

static int fs_open(const char* path, struct fuse_file_info* fi)
{
	return open_file(path, fi, FALSE);
}

static int fs_create(const char* path, mode_t mode, struct fuse_file_info* fi)
{
	(void)mode;
	return open_file(path, fi, TRUE);
}

static const Drive* get_drive(x11Drives* d, UINT64 handle)
{
	const UINT32 generation = (UINT32)(handle >> 32);
	if (d->stopped || !generation)
		return NULL;
	for (size_t i = 0; i < ARRAYSIZE(d->drives); i++)
	{
		if (d->drives[i].generation == generation)
			return &d->drives[i];
	}
	return NULL;
}

/* Count one FUSE operation, including any bytes transferred before a later
 * RDPDR chunk failed. Never include paths, handles or drive names. */
static int drive_io_result(x11Drives* d, BOOL writing, size_t bytes, int rc)
{
	shadow_device_add(d->metrics, writing ? SD_DRIVE_WRITE_OPS : SD_DRIVE_READ_OPS, 1);
	if (bytes)
		shadow_device_add(d->metrics, writing ? SD_DRIVE_WRITE_BYTES : SD_DRIVE_READ_BYTES, bytes);
	if (rc < 0)
		shadow_device_add(d->metrics, writing ? SD_DRIVE_WRITE_ERRORS : SD_DRIVE_READ_ERRORS, 1);
	return rc < 0 ? rc : (int)bytes;
}

static int fs_read(const char* path, char* buf, size_t len, off_t offset, struct fuse_file_info* fi)
{
	x11Drives* d = fuse_get_context()->private_data;
	(void)path;
	if (offset < 0 || len > INT_MAX)
		return drive_io_result(d, FALSE, 0, -EINVAL);
	pthread_mutex_lock(&d->lock);
	const Drive* drive = get_drive(d, fi->fh);
	int rc = drive ? 0 : -ENODEV;
	size_t total = 0;
	while (drive && total < len)
	{
		d->ioLimit = shadow_drive_chunk(d->metrics, len - total, sizeof(d->data));
		rc = wait_reply(d,
		                d->channel->DriveReadFileEx(d->channel, d, drive->id, (UINT32)fi->fh,
		                                            d->ioLimit, (UINT64)offset + total),
		                drive);
		if (rc <= 0)
			break;
		memcpy(buf + total, d->data, (size_t)rc);
		total += (size_t)rc;
	}
	pthread_mutex_unlock(&d->lock);
	return drive_io_result(d, FALSE, total, rc);
}

static int fs_write(const char* path, const char* buf, size_t len, off_t offset,
                    struct fuse_file_info* fi)
{
	x11Drives* d = fuse_get_context()->private_data;
	(void)path;
	if (!d->writable)
		return drive_io_result(d, TRUE, 0, -EROFS);
	if (offset < 0 || len > INT_MAX)
		return drive_io_result(d, TRUE, 0, -EINVAL);
	pthread_mutex_lock(&d->lock);
	const Drive* drive = get_drive(d, fi->fh);
	int rc = drive ? 0 : -ENODEV;
	size_t total = 0;
	while (drive && total < len)
	{
		d->ioLimit = shadow_drive_chunk(d->metrics, len - total, MAX_IO_SIZE);
		rc = wait_reply(d,
		                d->channel->DriveWriteFileEx(d->channel, d, drive->id, (UINT32)fi->fh,
		                                             buf + total, d->ioLimit,
		                                             (UINT64)offset + total),
		                drive);
		if (rc <= 0)
			break;
		total += (size_t)rc;
	}
	d->cachedDrive = 0;
	pthread_mutex_unlock(&d->lock);
	return drive_io_result(d, TRUE, total, rc);
}

/* All path mutations exclude the root and individual drive mount points.
 * Drop directory metadata on either side of the request, including errors. */
typedef enum
{
	DRIVE_MKDIR,
	DRIVE_UNLINK,
	DRIVE_RMDIR,
	DRIVE_TRUNCATE,
	DRIVE_RENAME
} PathOperation;

static int mutate(x11Drives* d, const Drive* drive, const char* path, PathOperation op,
                  const char* target, BOOL replace, off_t size)
{
	if (d->stopped || !drive)
		return -ENODEV;
	if (!*path || !d->writable)
		return -EROFS;
	RdpdrServerContext* ch = d->channel;
	struct stat st = { 0 };
	const UINT32 id = drive->id;
	int rc = lookup(d, drive, path, &st);
	if (op == DRIVE_MKDIR)
	{
		if (!rc)
			return -EEXIST;
		if (rc != -ENOENT)
			return rc;
		return wait_reply(d, ch->DriveCreateDirectory(ch, d, id, path), drive);
	}
	if (rc < 0)
		return rc;
	switch (op)
	{
		case DRIVE_UNLINK:
			if (S_ISDIR(st.st_mode))
				return -EISDIR;
			return wait_reply(d, ch->DriveDeleteFile(ch, d, id, path), drive);
		case DRIVE_RMDIR:
			if (!S_ISDIR(st.st_mode))
				return -ENOTDIR;
			/* Some RDP clients recursively remove folders on delete-on-close.
			 * Never issue that request for a nonempty or unreadable folder. */
			rc = list_directory(d, drive, path);
			if (rc)
				return rc;
			if (d->hasChildren)
				return -ENOTEMPTY;
			return wait_reply(d, ch->DriveDeleteDirectory(ch, d, id, path), drive);
		case DRIVE_TRUNCATE:
			if (!S_ISREG(st.st_mode))
				return -EISDIR;
			return wait_reply(d, ch->DriveSetFileSize(ch, d, id, path, (UINT64)size), drive);
		case DRIVE_RENAME:
			if (resolve(d, &target) != drive)
				return -EXDEV;
			if (!*target)
				return -EROFS;
			return wait_reply(d, ch->DriveRenameFileEx(ch, d, id, path, target, replace), drive);
		default:
			return -EINVAL;
	}
}

static int change_path(const char* path, PathOperation op, const char* target, BOOL replace,
                       off_t size)
{
	x11Drives* d = fuse_get_context()->private_data;
	pthread_mutex_lock(&d->lock);
	const Drive* drive = resolve(d, &path);
	d->cachedDrive = 0;
	const int rc = mutate(d, drive, path, op, target, replace, size);
	d->cachedDrive = 0;
	pthread_mutex_unlock(&d->lock);
	return rc;
}

static int fs_mkdir(const char* path, mode_t mode)
{
	(void)mode;
	return change_path(path, DRIVE_MKDIR, NULL, FALSE, 0);
}

static int fs_unlink(const char* path)
{
	return change_path(path, DRIVE_UNLINK, NULL, FALSE, 0);
}

static int fs_rmdir(const char* path)
{
	return change_path(path, DRIVE_RMDIR, NULL, FALSE, 0);
}

static int fs_truncate(const char* path, off_t size, struct fuse_file_info* fi)
{
	(void)fi;
	if (size < 0)
		return -EINVAL;
	return change_path(path, DRIVE_TRUNCATE, NULL, FALSE, size);
}

static int fs_rename(const char* path, const char* newpath, unsigned int flags)
{
	if (flags & ~(unsigned int)RENAME_NOREPLACE)
		return -EINVAL;
	return change_path(path, DRIVE_RENAME, newpath, !(flags & RENAME_NOREPLACE), 0);
}

static int fs_release(const char* path, struct fuse_file_info* fi)
{
	x11Drives* d = fuse_get_context()->private_data;
	(void)path;
	pthread_mutex_lock(&d->lock);
	const Drive* drive = get_drive(d, fi->fh);
	int rc = 0;
	if (drive)
		rc = wait_reply(d, d->channel->DriveCloseFile(d->channel, d, drive->id, (UINT32)fi->fh),
		                drive);
	pthread_mutex_unlock(&d->lock);
	return rc;
}

static const struct fuse_operations drive_operations = {
	.getattr = fs_getattr,
	.readdir = fs_readdir,
	.open = fs_open,
	.create = fs_create,
	.mkdir = fs_mkdir,
	.unlink = fs_unlink,
	.rmdir = fs_rmdir,
	.truncate = fs_truncate,
	.rename = fs_rename,
	.write = fs_write,
	.read = fs_read,
	.release = fs_release,
};

static void* drive_loop(void* arg)
{
	x11Drives* d = arg;
	shadow_device_set(d->metrics, SD_DRIVE_WRITABLE, d->writable ? 1 : 0);
	shadow_device_set(d->metrics, SD_DRIVE_MOUNTED, 1);
	if (fuse_loop(d->fs) < 0)
		WLog_WARN(TAG, "FUSE loop stopped");
	shadow_device_set(d->metrics, SD_DRIVE_MOUNTED, 0);
	shadow_device_set(d->metrics, SD_DRIVE_WRITABLE, 0);
	return NULL;
}

/* Keep the symlink inode pinned across the session. A link recreated by
 * another process, even to the same target, belongs to that process. */
static BOOL unlink_owned(const char* path, int fd)
{
	struct stat held = { 0 };
	struct stat current = { 0 };
	return fstat(fd, &held) == 0 && S_ISLNK(held.st_mode) && held.st_uid == getuid() &&
	       lstat(path, &current) == 0 && current.st_dev == held.st_dev &&
	       current.st_ino == held.st_ino && unlink(path) == 0;
}

static BOOL stale_drive_link(const x11Drives* d, int fd)
{
	char target[PATH_MAX];
	const ssize_t n = readlinkat(fd, "", target, sizeof(target));
	const size_t length = strlen(d->mountpath);
	if (n < 0 || (size_t)n != length || memcmp(target, d->mountpath, length - 6))
		return FALSE;
	target[length] = '\0';
	const char* suffix = target + length - 6;
	if (strspn(suffix, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != 6)
		return FALSE;
	if (strcmp(target, d->mountpath) == 0)
		return FALSE;

	/* A service restart can kill the old server before x11_drives_stop().
	 * Recovery can then leave the empty mkdtemp directory behind.
	 * Only reclaim our private mount point on the runtime filesystem.
	 * rmdir is the final check: it rejects live mounts (including bind
	 * mounts), nonempty directories and symlinks without following them. */
	struct stat link = { 0 };
	struct stat st = { 0 };
	if (fstat(fd, &link) || !S_ISLNK(link.st_mode) || link.st_uid != getuid())
		return FALSE;
	if (lstat(target, &st) < 0)
		return errno == ENOENT;
	if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 07777) != 0700 ||
	    st.st_dev != link.st_dev)
		return FALSE;
	return rmdir(target) == 0;
}

static void publish_drive_link(x11Drives* d, const char* runtime)
{
	const char* opt = getenv("FREERDP_SHADOW_DRIVE_LINK");
	if (!opt)
		return;
	/* The single-client service needs an exact recovery target even when
	 * the user opted out of the shortcut. Both names fit the mount path. */
	if (!strcmp(opt, "1"))
		snprintf(d->linkpath, sizeof(d->linkpath), "%s/rdp-drives", runtime);
	else if (!strcmp(opt, "recovery"))
		snprintf(d->linkpath, sizeof(d->linkpath), "%s/.rdp-drive-mount", runtime);
	else
		return;
	if (symlink(d->mountpath, d->linkpath) < 0)
	{
		if (errno != EEXIST)
			goto fail;
		const int old = open(d->linkpath, O_PATH | O_NOFOLLOW | O_CLOEXEC);
		if (old < 0)
			goto fail;
		const BOOL removed = stale_drive_link(d, old) && unlink_owned(d->linkpath, old);
		close(old);
		if (!removed || symlink(d->mountpath, d->linkpath) < 0)
			goto fail;
	}
	d->linkfd = open(d->linkpath, O_PATH | O_NOFOLLOW | O_CLOEXEC);
	if (d->linkfd >= 0)
	{
		char target[PATH_MAX];
		const ssize_t n = readlinkat(d->linkfd, "", target, sizeof(target));
		if (n >= 0 && (size_t)n == strlen(d->mountpath) && !memcmp(target, d->mountpath, n))
			return;
		close(d->linkfd);
		d->linkfd = -1;
	}
fail:
	WLog_WARN(TAG, "Could not publish client drive shortcut at %s", d->linkpath);
}

static BOOL create_mount(x11Drives* d)
{
	d->linkfd = -1;
	const char* runtime = getenv("XDG_RUNTIME_DIR");
	struct stat st = { 0 };
	if (!runtime || runtime[0] != '/' || lstat(runtime, &st) != 0 || !S_ISDIR(st.st_mode) ||
	    st.st_uid != getuid() || (st.st_mode & 0077))
	{
		WLog_WARN(TAG, "Drive mounting requires a private XDG_RUNTIME_DIR");
		return FALSE;
	}
	int len = snprintf(d->mountpath, sizeof(d->mountpath), "%s/rdp-drives-XXXXXX", runtime);
	if (len < 0 || (size_t)len >= sizeof(d->mountpath) || !mkdtemp(d->mountpath))
		return FALSE;

	char program[] = "rdp-drives";
	/* libfuse's auto_unmount keeps a socket and a privileged fusermount3
	 * alive until process exit, even after fuse_unmount(). Shadow serves
	 * many connections per process. Unmount in x11_drives_stop() instead. */
	char options[] = "-onoexec,nosuid,nodev,default_permissions,fsname=rdp-drives";
	char readonly[] = "-oro";
	char readwrite[] = "-orw";
	char* argv[] = { program, options, d->writable ? readwrite : readonly, NULL };
	struct fuse_args args = FUSE_ARGS_INIT(3, argv);
	d->fs = fuse_new(&args, &drive_operations, sizeof(drive_operations), d);
	fuse_opt_free_args(&args);
	if (!d->fs || fuse_mount(d->fs, d->mountpath) != 0)
	{
		rmdir(d->mountpath);
		return FALSE;
	}
	d->mounted = TRUE;
	if (pthread_create(&d->thread, NULL, drive_loop, d) != 0)
		return FALSE;
	d->running = TRUE;
	publish_drive_link(d, runtime);
	WLog_INFO(TAG, "%s client drives at %s", d->writable ? "Read-write" : "Read-only",
	          d->mountpath);
	return TRUE;
}

x11Drives* x11_drives_start(rdpShadowClient* client)
{
	if (!client->encoder ||
	    !WTSVirtualChannelManagerIsChannelJoined(client->vcm, RDPDR_SVC_CHANNEL_NAME))
		return NULL;
	x11Drives* d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->metrics = &client->encoder->perf.devices;
	if (pthread_mutex_init(&d->lock, NULL) != 0)
		goto fail_mutex;
	pthread_condattr_t attr;
	if (pthread_condattr_init(&attr) != 0)
		goto fail_attr;
	const BOOL failed = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0 ||
	                    pthread_cond_init(&d->changed, &attr) != 0;
	pthread_condattr_destroy(&attr);
	if (failed)
		goto fail_attr;
	d->channel = rdpdr_server_context_new(client->vcm);
	if (!d->channel)
		goto fail;
	d->channel->data = d;
	d->channel->supported = RDPDR_DTYP_FILESYSTEM;
	d->channel->OnDriveCreate = drive_created;
	d->channel->OnDriveDelete = drive_deleted;
	d->channel->OnDriveOpenFileComplete = opened;
	d->channel->OnDriveReadFileComplete = received;
	d->channel->OnDriveCloseFileComplete = completed;
	d->channel->OnDriveQueryDirectoryComplete = listed;
	const char* mode = getenv("FREERDP_SHADOW_DRIVES");
	d->writable = mode && !strcmp(mode, "rw");
	d->channel->OnDriveCreateDirectoryComplete = completed;
	d->channel->OnDriveDeleteDirectoryComplete = completed;
	d->channel->OnDriveDeleteFileComplete = completed;
	d->channel->OnDriveRenameFileComplete = completed;
	d->channel->OnDriveSetFileInformationComplete = completed;
	d->channel->OnDriveWriteFileComplete = written;
	if (!create_mount(d) || d->channel->Start(d->channel) != CHANNEL_RC_OK)
		goto fail;
	return d;
fail:
	WLog_WARN(TAG, "Drive redirection unavailable");
	x11_drives_stop(d);
	return NULL;
fail_attr:
	pthread_mutex_destroy(&d->lock);
fail_mutex:
	free(d);
	return NULL;
}

void x11_drives_stop(x11Drives* d)
{
	if (!d)
		return;
	pthread_mutex_lock(&d->lock);
	d->stopped = TRUE;
	pthread_cond_signal(&d->changed);
	pthread_mutex_unlock(&d->lock);
	if (d->mounted)
	{
		fuse_exit(d->fs);
		fuse_unmount(d->fs);
		if (d->running)
			pthread_join(d->thread, NULL);
		if (d->linkfd >= 0)
		{
			unlink_owned(d->linkpath, d->linkfd);
			close(d->linkfd);
		}
		rmdir(d->mountpath);
	}
	if (d->channel)
	{
		d->channel->Stop(d->channel);
		rdpdr_server_context_free(d->channel);
	}
	if (d->fs)
		fuse_destroy(d->fs);
	shadow_device_set(d->metrics, SD_DRIVES, 0);
	free(d->entries);
	pthread_cond_destroy(&d->changed);
	pthread_mutex_destroy(&d->lock);
	free(d);
}
