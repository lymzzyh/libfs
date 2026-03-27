#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ext4.h>
#include <ext4_mkfs.h>
#include <ext4_xattr.h>

#define TEST_IMAGE_SIZE (32u * 1024u * 1024u)
#define TEST_BLOCK_SIZE 4096u
#define TEST_DEV_NAME   "xattr-smoke-dev"
#define TEST_MOUNT      "/xattr_smoke/"
#define TEST_FILE       TEST_MOUNT "sample"

struct host_blockdev
{
    struct ext4_blockdev_iface iface;
    struct ext4_blockdev       bdev;
    char                       image_path[PATH_MAX];
    int                        fd;
    uint64_t                   image_size;
};

static void failf (const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    fprintf (stderr, "%s:%d: ", file, line);
    va_start (ap, fmt);
    vfprintf (stderr, fmt, ap);
    va_end (ap);
    fputc ('\n', stderr);
}

#define CHECK_OK(expr)                                                         \
    do                                                                         \
    {                                                                          \
        int _rc = (expr);                                                      \
        if (_rc != EOK)                                                        \
        {                                                                      \
            rc = _rc;                                                          \
            failf (__FILE__, __LINE__, "%s failed: rc=%d (%s)", #expr, _rc,    \
                   strerror (_rc));                                             \
            goto out;                                                          \
        }                                                                      \
    } while (0)

#define CHECK_TRUE(expr)                                                       \
    do                                                                         \
    {                                                                          \
        if (!(expr))                                                           \
        {                                                                      \
            rc = EINVAL;                                                       \
            failf (__FILE__, __LINE__, "assertion failed: %s", #expr);         \
            goto out;                                                          \
        }                                                                      \
    } while (0)

static int host_transfer (int fd, void *buf, uint64_t off, uint32_t len,
                          bool write)
{
    uint8_t *p = (uint8_t *)buf;

    while (len)
    {
        ssize_t done;

        if (write)
            done = pwrite (fd, p, len, (off_t)off);
        else
            done = pread (fd, p, len, (off_t)off);

        if (done < 0)
            return errno;
        if (done == 0)
            return EIO;

        p += (size_t)done;
        off += (uint64_t)done;
        len -= (uint32_t)done;
    }

    return EOK;
}

static int host_block_open (struct ext4_blockdev *bdev)
{
    struct host_blockdev *host = (struct host_blockdev *)bdev->bdif->p_user;
    struct stat           st;

    host->fd = open (host->image_path, O_RDWR);
    if (host->fd < 0)
        return errno;

    if (fstat (host->fd, &st) != 0)
    {
        int err = errno;
        close (host->fd);
        host->fd = -1;
        return err;
    }

    if ((uint64_t)st.st_size < host->image_size)
    {
        int err = EINVAL;
        close (host->fd);
        host->fd = -1;
        return err;
    }

    return EOK;
}

static int host_block_read (struct ext4_blockdev *bdev, void *buf,
                            uint64_t blk_id, uint32_t blk_cnt)
{
    struct host_blockdev *host = (struct host_blockdev *)bdev->bdif->p_user;
    uint64_t              off  = blk_id * (uint64_t)bdev->bdif->ph_bsize;
    uint32_t              len  = blk_cnt * bdev->bdif->ph_bsize;

    return host_transfer (host->fd, buf, off, len, false);
}

static int host_block_write (struct ext4_blockdev *bdev, const void *buf,
                             uint64_t blk_id, uint32_t blk_cnt)
{
    struct host_blockdev *host = (struct host_blockdev *)bdev->bdif->p_user;
    uint64_t              off  = blk_id * (uint64_t)bdev->bdif->ph_bsize;
    uint32_t              len  = blk_cnt * bdev->bdif->ph_bsize;

    return host_transfer (host->fd, (void *)buf, off, len, true);
}

static int host_block_close (struct ext4_blockdev *bdev)
{
    struct host_blockdev *host = (struct host_blockdev *)bdev->bdif->p_user;

    if (host->fd >= 0)
    {
        if (fsync (host->fd) != 0)
        {
            int err = errno;
            close (host->fd);
            host->fd = -1;
            return err;
        }

        if (close (host->fd) != 0)
        {
            host->fd = -1;
            return errno;
        }
        host->fd = -1;
    }

    return EOK;
}

static int host_block_noop (struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}

static int host_blockdev_init (struct host_blockdev *host, const char *path,
                               uint64_t image_size)
{
    memset (host, 0, sizeof (*host));
    host->fd         = -1;
    host->image_size = image_size;

    if (strlen (path) >= sizeof (host->image_path))
        return ENAMETOOLONG;
    strcpy (host->image_path, path);

    host->iface.open     = host_block_open;
    host->iface.bread    = host_block_read;
    host->iface.bwrite   = host_block_write;
    host->iface.close    = host_block_close;
    host->iface.lock     = host_block_noop;
    host->iface.unlock   = host_block_noop;
    host->iface.ph_bsize = TEST_BLOCK_SIZE;
    host->iface.ph_bcnt  = image_size / TEST_BLOCK_SIZE;
    host->iface.ph_bbuf  = calloc (1, TEST_BLOCK_SIZE);
    if (!host->iface.ph_bbuf)
        return ENOMEM;

    host->iface.p_user = host;
    host->bdev.bdif    = &host->iface;
    host->bdev.part_offset = 0;
    host->bdev.part_size   = image_size;

    return EOK;
}

static void host_blockdev_fini (struct host_blockdev *host)
{
    if (host->fd >= 0)
        close (host->fd);
    free (host->iface.ph_bbuf);
    host->iface.ph_bbuf = NULL;
}

static int create_image (char *image_path, size_t path_len)
{
    char tmpl[] = "/tmp/lwext4_xattr_smoke_XXXXXX";
    int  fd;

    if (strlen (tmpl) + 1 > path_len)
        return ENAMETOOLONG;

    fd = mkstemp (tmpl);
    if (fd < 0)
        return errno;

    if (ftruncate (fd, TEST_IMAGE_SIZE) != 0)
    {
        int err = errno;
        close (fd);
        unlink (tmpl);
        return err;
    }

    if (close (fd) != 0)
    {
        int err = errno;
        unlink (tmpl);
        return err;
    }

    strcpy (image_path, tmpl);
    return EOK;
}

static void fill_pattern (uint8_t *buf, size_t len, uint8_t seed)
{
    size_t i;

    for (i = 0; i < len; ++i)
        buf[i] = (uint8_t)(seed + (uint8_t)i * 17u);
}

static bool buffer_matches (const uint8_t *buf, const uint8_t *ref, size_t len)
{
    return memcmp (buf, ref, len) == 0;
}

static bool list_contains (const char *list, size_t list_size, const char *name)
{
    size_t off = 0;

    while (off < list_size)
    {
        size_t cur_len = strlen (list + off);
        if (strcmp (list + off, name) == 0)
            return true;
        off += cur_len + 1;
    }

    return false;
}

static size_t list_count (const char *list, size_t list_size)
{
    size_t off   = 0;
    size_t count = 0;

    while (off < list_size)
    {
        size_t cur_len = strlen (list + off);
        ++count;
        off += cur_len + 1;
    }

    return count;
}

int main (void)
{
    int                 rc = EOK;
    char                image_path[PATH_MAX];
    struct host_blockdev host;
    struct ext4_fs       mkfs_fs;
    bool                 mounted = false;
    bool                 registered = false;
    uint8_t              small_buf[] = "alpha-one";
    uint8_t              small_buf2[] = "alpha-two";
    uint8_t              exact_buf[] = { 0xde, 0xad, 0xbe };
    uint8_t              large_buf[3072];
    uint8_t              read_buf[sizeof (large_buf)];
    uint8_t              tiny_buf[8];
    size_t               data_len = 0;
    size_t               list_len  = 0;
    char                *xattr_list = NULL;
    ext4_file            file;
    uint8_t              idx;
    size_t               name_len;
    bool                 found;

    fill_pattern (large_buf, sizeof (large_buf), 0x3a);

    rc = create_image (image_path, sizeof (image_path));
    if (rc != EOK)
    {
        failf (__FILE__, __LINE__, "create_image failed: rc=%d (%s)", rc,
               strerror (rc));
        return 1;
    }

    rc = host_blockdev_init (&host, image_path, TEST_IMAGE_SIZE);
    if (rc != EOK)
    {
        failf (__FILE__, __LINE__, "host_blockdev_init failed: rc=%d (%s)", rc,
               strerror (rc));
        unlink (image_path);
        return 1;
    }

    ext4_device_unregister_all ();
    CHECK_OK (ext4_device_register (&host.bdev, TEST_DEV_NAME));
    registered = true;

    memset (&mkfs_fs, 0, sizeof (mkfs_fs));
    {
        struct ext4_mkfs_info info;

        memset (&info, 0, sizeof (info));
        info.len        = TEST_IMAGE_SIZE;
        info.block_size = TEST_BLOCK_SIZE;
        info.journal    = false;
        info.label      = "xattr-smoke";

        CHECK_OK (ext4_mkfs (&mkfs_fs, &host.bdev, &info, F_SET_EXT4));
    }

    CHECK_OK (ext4_mount (TEST_DEV_NAME, TEST_MOUNT, false));
    mounted = true;

    CHECK_OK (ext4_fopen (&file, TEST_FILE, "wb"));
    CHECK_OK (ext4_fclose (&file));

    found = true;
    idx   = 0;
    name_len = 0;
    CHECK_TRUE (ext4_extract_xattr_name ("user.", strlen ("user."), &idx,
                                         &name_len, &found)
                == NULL);
    CHECK_TRUE (!found);

    found = false;
    idx   = 0;
    name_len = 0;
    {
        const char *short_name
            = ext4_extract_xattr_name ("user.alpha", strlen ("user.alpha"),
                                       &idx, &name_len, &found);
        CHECK_TRUE (found);
        CHECK_TRUE (idx == 1);
        CHECK_TRUE (name_len == strlen ("alpha"));
        CHECK_TRUE (short_name != NULL);
        CHECK_TRUE (strncmp (short_name, "alpha", name_len) == 0);
    }

    found = false;
    idx   = 0;
    name_len = 0;
    {
        const char *short_name = ext4_extract_xattr_name (
            "system.posix_acl_access", strlen ("system.posix_acl_access"),
            &idx, &name_len, &found);
        CHECK_TRUE (found);
        CHECK_TRUE (idx == 2);
        CHECK_TRUE (short_name == NULL);
        CHECK_TRUE (name_len == 0);
    }

    CHECK_TRUE (ext4_setxattr (TEST_FILE, "bad.alpha", strlen ("bad.alpha"),
                               small_buf, strlen ((char *)small_buf))
                == EINVAL);

    {
        size_t prefix_len = 0;
        const char *prefix = ext4_get_xattr_name_prefix (1, &prefix_len);
        CHECK_TRUE (prefix != NULL);
        CHECK_TRUE (prefix_len == strlen ("user."));
        CHECK_TRUE (strncmp (prefix, "user.", prefix_len) == 0);
    }

    CHECK_OK (ext4_setxattr (TEST_FILE, "user.alpha", strlen ("user.alpha"),
                             small_buf, strlen ((char *)small_buf)));
    CHECK_OK (ext4_setxattr (TEST_FILE, "user.alpha", strlen ("user.alpha"),
                             small_buf2, strlen ((char *)small_buf2)));
    CHECK_OK (ext4_setxattr (TEST_FILE, "user.empty", strlen ("user.empty"),
                             NULL, 0));
    CHECK_OK (ext4_setxattr (TEST_FILE, "system.posix_acl_access",
                             strlen ("system.posix_acl_access"), exact_buf,
                             sizeof (exact_buf)));
    CHECK_OK (ext4_setxattr (TEST_FILE, "user.big", strlen ("user.big"),
                             large_buf, sizeof (large_buf)));

    CHECK_OK (ext4_getxattr (TEST_FILE, "user.alpha", strlen ("user.alpha"),
                             read_buf, sizeof (read_buf), &data_len));
    CHECK_TRUE (data_len == strlen ((char *)small_buf2));
    CHECK_TRUE (
        buffer_matches (read_buf, small_buf2, strlen ((char *)small_buf2)));

    CHECK_OK (ext4_getxattr (TEST_FILE, "user.big", strlen ("user.big"),
                             read_buf, sizeof (read_buf), &data_len));
    CHECK_TRUE (data_len == sizeof (large_buf));
    CHECK_TRUE (buffer_matches (read_buf, large_buf, sizeof (large_buf)));

    CHECK_OK (ext4_getxattr (TEST_FILE, "user.empty", strlen ("user.empty"),
                             read_buf, sizeof (read_buf), &data_len));
    CHECK_TRUE (data_len == 0);

    CHECK_OK (ext4_getxattr (
        TEST_FILE, "system.posix_acl_access",
        strlen ("system.posix_acl_access"), read_buf, sizeof (read_buf),
        &data_len));
    CHECK_TRUE (data_len == sizeof (exact_buf));
    CHECK_TRUE (buffer_matches (read_buf, exact_buf, sizeof (exact_buf)));

    CHECK_OK (ext4_getxattr (TEST_FILE, "user.big", strlen ("user.big"),
                             tiny_buf, sizeof (tiny_buf), &data_len));
    CHECK_TRUE (data_len == sizeof (large_buf));
    CHECK_TRUE (buffer_matches (tiny_buf, large_buf, sizeof (tiny_buf)));

    CHECK_OK (ext4_listxattr (TEST_FILE, NULL, 0, &list_len));
    CHECK_TRUE (list_len > 0);
    xattr_list = calloc (1, list_len);
    CHECK_TRUE (xattr_list != NULL);
    CHECK_OK (ext4_listxattr (TEST_FILE, xattr_list, list_len, &list_len));
    CHECK_TRUE (list_count (xattr_list, list_len) == 4);
    CHECK_TRUE (list_contains (xattr_list, list_len, "user.alpha"));
    CHECK_TRUE (list_contains (xattr_list, list_len, "user.big"));
    CHECK_TRUE (list_contains (xattr_list, list_len, "user.empty"));
    CHECK_TRUE (list_contains (xattr_list, list_len,
                               "system.posix_acl_access"));
    free (xattr_list);
    xattr_list = NULL;

    CHECK_TRUE (ext4_removexattr (TEST_FILE, "user.missing",
                                  strlen ("user.missing"))
                == ENODATA);

    CHECK_OK (ext4_cache_flush (TEST_MOUNT));
    CHECK_OK (ext4_umount (TEST_MOUNT));
    mounted = false;

    CHECK_OK (ext4_mount (TEST_DEV_NAME, TEST_MOUNT, false));
    mounted = true;

    CHECK_OK (ext4_getxattr (TEST_FILE, "user.alpha", strlen ("user.alpha"),
                             read_buf, sizeof (read_buf), &data_len));
    CHECK_TRUE (data_len == strlen ((char *)small_buf2));
    CHECK_TRUE (
        buffer_matches (read_buf, small_buf2, strlen ((char *)small_buf2)));

    CHECK_OK (ext4_getxattr (TEST_FILE, "user.big", strlen ("user.big"),
                             read_buf, sizeof (read_buf), &data_len));
    CHECK_TRUE (data_len == sizeof (large_buf));
    CHECK_TRUE (buffer_matches (read_buf, large_buf, sizeof (large_buf)));

    CHECK_OK (ext4_removexattr (TEST_FILE, "user.alpha", strlen ("user.alpha")));
    rc = ext4_getxattr (TEST_FILE, "user.alpha", strlen ("user.alpha"),
                        read_buf, sizeof (read_buf), &data_len);
    CHECK_TRUE (rc == ENODATA);

    CHECK_OK (ext4_listxattr (TEST_FILE, NULL, 0, &list_len));
    xattr_list = NULL;
    if (list_len)
    {
        xattr_list = calloc (1, list_len);
        CHECK_TRUE (xattr_list != NULL);
        CHECK_OK (ext4_listxattr (TEST_FILE, xattr_list, list_len, &list_len));
        CHECK_TRUE (list_count (xattr_list, list_len) == 3);
        CHECK_TRUE (list_contains (xattr_list, list_len, "user.big"));
        CHECK_TRUE (list_contains (xattr_list, list_len, "user.empty"));
        CHECK_TRUE (list_contains (xattr_list, list_len,
                                   "system.posix_acl_access"));
        free (xattr_list);
        xattr_list = NULL;
    }

    CHECK_OK (ext4_removexattr (TEST_FILE, "user.big", strlen ("user.big")));
    CHECK_OK (ext4_cache_flush (TEST_MOUNT));
    CHECK_OK (ext4_umount (TEST_MOUNT));
    mounted = false;

    CHECK_OK (ext4_mount (TEST_DEV_NAME, TEST_MOUNT, false));
    mounted = true;

    rc = ext4_getxattr (TEST_FILE, "user.big", strlen ("user.big"), read_buf,
                        sizeof (read_buf), &data_len);
    CHECK_TRUE (rc == ENODATA);
    CHECK_OK (ext4_getxattr (
        TEST_FILE, "system.posix_acl_access",
        strlen ("system.posix_acl_access"), read_buf, sizeof (read_buf),
        &data_len));
    CHECK_TRUE (data_len == sizeof (exact_buf));
    CHECK_TRUE (buffer_matches (read_buf, exact_buf, sizeof (exact_buf)));

    CHECK_OK (ext4_getxattr (TEST_FILE, "user.empty", strlen ("user.empty"),
                             read_buf, sizeof (read_buf), &data_len));
    CHECK_TRUE (data_len == 0);

    CHECK_OK (ext4_removexattr (TEST_FILE, "system.posix_acl_access",
                                strlen ("system.posix_acl_access")));
    CHECK_OK (ext4_removexattr (TEST_FILE, "user.empty",
                                strlen ("user.empty")));

    CHECK_OK (ext4_cache_flush (TEST_MOUNT));
    CHECK_OK (ext4_umount (TEST_MOUNT));
    mounted = false;

    CHECK_OK (ext4_mount (TEST_DEV_NAME, TEST_MOUNT, false));
    mounted = true;

    rc = ext4_getxattr (TEST_FILE, "user.big", strlen ("user.big"), read_buf,
                        sizeof (read_buf), &data_len);
    CHECK_TRUE (rc == ENODATA);
    rc = ext4_getxattr (TEST_FILE, "system.posix_acl_access",
                        strlen ("system.posix_acl_access"), read_buf,
                        sizeof (read_buf), &data_len);
    CHECK_TRUE (rc == ENODATA);
    rc = ext4_getxattr (TEST_FILE, "user.empty", strlen ("user.empty"),
                        read_buf, sizeof (read_buf), &data_len);
    CHECK_TRUE (rc == ENODATA);

    rc = EOK;

out:
    if (xattr_list)
        free (xattr_list);

    if (mounted)
        ext4_umount (TEST_MOUNT);

    if (registered)
    {
        ext4_device_unregister_all ();
    }

    host_blockdev_fini (&host);
    unlink (image_path);

    if (rc != EOK)
        return 1;

    puts ("ext4_xattr_smoke: PASS");
    return 0;
}
