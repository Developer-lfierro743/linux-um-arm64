/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 * Licensed under the GPL
 */

#include <stdio.h>
#include <stddef.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/vfs.h>
#include <sys/syscall.h>
#include "hostfs.h"
#include <utime.h>


/*
 * ASL HostFS RC1: read-only export descriptor.
 * Initialized before filesystem registration.
 */
static int export_fd = -1;
static const char *export_root;
static size_t export_root_len;

int hostfs_init_export(const char *root)
{
	struct stat st;
	const char *part, *end;
	char component[256];
	size_t len;
	int fd, next, err;

	if (export_fd >= 0)
		return -EBUSY;

	if (!root || root[0] != '/' || root[1] == 0)
		return -EINVAL;

	fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	part = root + 1;

	for (;;) {
		end = strchr(part, '/');
		len = end ? (size_t)(end - part) : strlen(part);

		if (!len || len >= sizeof(component)) {
			err = -EINVAL;
			goto fail;
		}

		memcpy(component, part, len);
		component[len] = 0;

		if (!strcmp(component, ".") ||
		    !strcmp(component, "..")) {
			err = -EINVAL;
			goto fail;
		}

		next = openat(fd, component,
			      O_PATH | O_DIRECTORY |
			      O_NOFOLLOW | O_CLOEXEC);

		if (next < 0) {
			err = -errno;
			goto fail;
		}

		close(fd);
		fd = next;

		if (!end)
			break;

		part = end + 1;
	}

	if (fstat(fd, &st) < 0) {
		err = -errno;
		goto fail;
	}

	if (!S_ISDIR(st.st_mode)) {
		err = -ENOTDIR;
		goto fail;
	}

	export_root = root;
	export_root_len = strlen(root);
	export_fd = fd;

	return 0;

fail:
	close(fd);
	return err;
}

void hostfs_close_export(void)
{
	if (export_fd >= 0) {
		close(export_fd);
		export_fd = -1;
		export_root = NULL;
		export_root_len = 0;
	}
}


/*
 * RC1 permits the export root and direct children only.
 * Never return an absolute path to a host filesystem syscall.
 */
static int export_relative(const char *path, const char **relative)
{
	const char *name;

	if (export_fd < 0 || !export_root || !path)
		return -EACCES;

	if (strncmp(path, export_root, export_root_len))
		return -EACCES;

	name = path + export_root_len;

	if (*name && *name != '/')
		return -EACCES;

	while (*name == '/')
		name++;

	if (!*name) {
		*relative = ".";
		return 0;
	}

	if (!strcmp(name, ".") ||
	    !strcmp(name, "..") ||
	    strchr(name, '/'))
		return -EACCES;

	*relative = name;
	return 0;
}


/*
 * Open metadata descriptors without following symlinks.
 * RC1 exposes only the export root and direct regular files.
 */
static int export_open_metadata(const char *path)
{
	const char *relative;
	struct stat st;
	int fd, err;

	err = export_relative(path, &relative);
	if (err)
		return err;

	fd = openat(export_fd, relative,
		    O_PATH | O_NOFOLLOW | O_CLOEXEC);

	if (fd < 0)
		return -errno;

	if (fstat(fd, &st) < 0) {
		err = -errno;
		close(fd);
		return err;
	}

	if (!strcmp(relative, ".")) {
		if (!S_ISDIR(st.st_mode)) {
			close(fd);
			return -ENOTDIR;
		}
	} else {
		if (!S_ISREG(st.st_mode) || st.st_nlink != 1) {
			close(fd);
			return -EACCES;
		}
	}

	return fd;
}

static void statx_to_hostfs(const struct statx *buf, struct hostfs_stat *p)
{
	p->ino = buf->stx_ino;
	p->mode = buf->stx_mode;
	p->nlink = buf->stx_nlink;
	p->uid = buf->stx_uid;
	p->gid = buf->stx_gid;
	p->size = buf->stx_size;
	p->atime.tv_sec = buf->stx_atime.tv_sec;
	p->atime.tv_nsec = buf->stx_atime.tv_nsec;
	p->ctime.tv_sec = buf->stx_ctime.tv_sec;
	p->ctime.tv_nsec = buf->stx_ctime.tv_nsec;
	p->mtime.tv_sec = buf->stx_mtime.tv_sec;
	p->mtime.tv_nsec = buf->stx_mtime.tv_nsec;
	if (buf->stx_mask & STATX_BTIME) {
		p->btime.tv_sec = buf->stx_btime.tv_sec;
		p->btime.tv_nsec = buf->stx_btime.tv_nsec;
	} else {
		memset(&p->btime, 0, sizeof(p->btime));
	}
	p->blksize = buf->stx_blksize;
	p->blocks = buf->stx_blocks;
	p->rdev.maj = buf->stx_rdev_major;
	p->rdev.min = buf->stx_rdev_minor;
	p->dev.maj = buf->stx_dev_major;
	p->dev.min = buf->stx_dev_minor;
}

int stat_file(const char *path, struct hostfs_stat *p, int fd)
{
	struct statx buf;
	int local_fd = -1;
	int err;

	if (fd < 0) {
		local_fd = export_open_metadata(path);
		if (local_fd < 0)
			return local_fd;

		fd = local_fd;
	}

	err = statx(fd, "",
		    AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW,
		    STATX_BASIC_STATS | STATX_BTIME, &buf);

	if (err < 0)
		err = -errno;

	if (local_fd >= 0)
		close(local_fd);

	if (err < 0)
		return err;

	statx_to_hostfs(&buf, p);
	return 0;
}

int access_file(char *path, int r, int w, int x)
{
	struct stat st;
	int fd, err;

	if (w)
		return -EROFS;

	fd = export_open_metadata(path);
	if (fd < 0)
		return fd;

	if (fstat(fd, &st) < 0) {
		err = -errno;
		close(fd);
		return err;
	}

	close(fd);

	if (x && !S_ISDIR(st.st_mode))
		return -EACCES;

	return 0;
}

int open_file(char *path, int r, int w, int append)
{
	const char *relative;
	struct stat before, after;
	int meta, fd, err;

	if (w || append)
		return -EROFS;

	if (!r)
		return -EINVAL;

	err = export_relative(path, &relative);
	if (err)
		return err;

	if (!strcmp(relative, "."))
		return -EISDIR;

	meta = export_open_metadata(path);
	if (meta < 0)
		return meta;

	if (fstat(meta, &before) < 0) {
		err = -errno;
		close(meta);
		return err;
	}

	fd = openat(export_fd, relative,
		    O_RDONLY | O_NOFOLLOW |
		    O_CLOEXEC | O_NONBLOCK);

	if (fd < 0) {
		err = -errno;
		close(meta);
		return err;
	}

	if (fstat(fd, &after) < 0) {
		err = -errno;
		close(fd);
		close(meta);
		return err;
	}

	close(meta);

	if (!S_ISREG(after.st_mode) ||
	    after.st_nlink != 1 ||
	    before.st_dev != after.st_dev ||
	    before.st_ino != after.st_ino) {
		close(fd);
		return -EACCES;
	}

	return fd;
}

void *open_dir(char *path, int *err_out)
{
	const char *relative;
	DIR *dir;
	int fd, err;

	err = export_relative(path, &relative);
	if (err) {
		*err_out = -err;
		return NULL;
	}

	if (strcmp(relative, ".")) {
		*err_out = EACCES;
		return NULL;
	}

	fd = openat(export_fd, ".",
		    O_RDONLY | O_DIRECTORY |
		    O_NOFOLLOW | O_CLOEXEC);

	if (fd < 0) {
		*err_out = errno;
		return NULL;
	}

	dir = fdopendir(fd);
	if (!dir) {
		*err_out = errno;
		close(fd);
		return NULL;
	}

	*err_out = 0;
	return dir;
}

void seek_dir(void *stream, unsigned long long pos)
{
	DIR *dir = stream;

	seekdir(dir, pos);
}

char *read_dir(void *stream, unsigned long long *pos_out,
               unsigned long long *ino_out, int *len_out,
               unsigned int *type_out)
{
	DIR *dir = stream;
	struct dirent *ent;
	struct stat st;
	int fd;

	fd = dirfd(dir);
	if (fd < 0)
		return NULL;

	while ((ent = readdir(dir)) != NULL) {
		if (!strcmp(ent->d_name, ".") ||
		    !strcmp(ent->d_name, "..")) {
			*type_out = DT_DIR;
		} else {
			if (fstatat(fd, ent->d_name, &st,
				    AT_SYMLINK_NOFOLLOW) < 0)
				continue;

			if (!S_ISREG(st.st_mode) ||
			    st.st_nlink != 1)
				continue;

			*type_out = DT_REG;
		}

		*len_out = strlen(ent->d_name);
		*ino_out = ent->d_ino;
		*pos_out = ent->d_off;

		return ent->d_name;
	}

	return NULL;
}

int read_file(int fd, unsigned long long *offset, char *buf, int len)
{
	int n;

	n = pread64(fd, buf, len, *offset);
	if (n < 0)
		return -errno;
	*offset += n;
	return n;
}

int write_file(int fd, unsigned long long *offset, const char *buf, int len)
{
	return -EROFS;
}

int lseek_file(int fd, long long offset, int whence)
{
	off64_t ret;

	ret = lseek64(fd, offset, whence);
	if (ret < 0)
		return -errno;

	return 0;
}

int fsync_file(int fd, int datasync)
{
	/* RC1 does not permit dirty host file data. */
	return 0;
}

int replace_file(int oldfd, int fd)
{
	int ret;

	if (export_fd < 0 ||
	    oldfd == export_fd || fd == export_fd)
		return -EPERM;

	if (oldfd == fd) {
		ret = fcntl(fd, F_GETFD);
		if (ret < 0)
			return -errno;

		ret = fcntl(fd, F_SETFD, ret | FD_CLOEXEC);
		return ret < 0 ? -errno : fd;
	}

	ret = dup3(oldfd, fd, O_CLOEXEC);
	return ret < 0 ? -errno : ret;
}

void close_file(void *stream)
{
	close(*((int *) stream));
}

void close_dir(void *stream)
{
	closedir(stream);
}

int file_create(char *name, int mode)
{
	return -EROFS;
}

int set_attr(const char *file, struct hostfs_iattr *attrs, int fd)
{
	return -EROFS;
}

int make_symlink(const char *from, const char *to)
{
	return -EROFS;
}

int unlink_file(const char *file)
{
	return -EROFS;
}

int do_mkdir(const char *file, int mode)
{
	return -EROFS;
}

int hostfs_do_rmdir(const char *file)
{
	return -EROFS;
}

int do_mknod(const char *file, int mode, unsigned int major, unsigned int minor)
{
	return -EROFS;
}

int link_file(const char *to, const char *from)
{
	return -EROFS;
}

int hostfs_do_readlink(char *file, char *buf, int size)
{
	return -EACCES;
}

int rename_file(char *from, char *to)
{
	return -EROFS;
}

int rename2_file(char *from, char *to, unsigned int flags)
{
	return -EROFS;
}

int do_statfs(char *root, long *bsize_out, long long *blocks_out,
	      long long *bfree_out, long long *bavail_out,
	      long long *files_out, long long *ffree_out,
	      void *fsid_out, int fsid_size, long *namelen_out)
{
	struct statfs64 buf;
	int err;

	if (export_fd < 0)
		return -EACCES;

	err = fstatfs64(export_fd, &buf);
	if (err < 0)
		return -errno;

	*bsize_out = buf.f_bsize;
	*blocks_out = buf.f_blocks;
	*bfree_out = buf.f_bfree;
	*bavail_out = buf.f_bavail;
	*files_out = buf.f_files;
	*ffree_out = buf.f_ffree;
	memcpy(fsid_out, &buf.f_fsid,
	       sizeof(buf.f_fsid) > fsid_size ? fsid_size :
	       sizeof(buf.f_fsid));
	*namelen_out = buf.f_namelen;

	return 0;
}
