/* B1C172A9-F6EB-A737-CD3A-CBCFCBDBE26B */

#include "../inode/inode.h"
#include <errno.h>
#include <fs/fs.h>
#include <fs/ioctl.h>
#include <fs/procfs.h>
#include <fs/statfs.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <ttos_init.h>

struct vfs_procfs_dir_s
{
    struct fs_dirent_s base;
    struct procfs_dir *dir;
    int d_off;
};

struct vfs_procfs_file_s
{
    struct procfs_file *file;
    char *file_path;
    int refs;
};

static int vfs_procfs_open(struct file *filep, const char *relpath, int oflags, mode_t mode);
static int vfs_procfs_close(struct file *filep);
static ssize_t vfs_procfs_read(struct file *filep, char *buffer, size_t buflen);
static ssize_t vfs_procfs_write(struct file *filep, const char *buffer, size_t buflen);
static off_t vfs_procfs_seek(struct file *filep, off_t offset, int whence);
static int vfs_procfs_ioctl(struct file *filep, int cmd, unsigned long arg);
static int vfs_procfs_sync(struct file *filep);
static int vfs_procfs_dup(const struct file *oldp, struct file *newp);
static int vfs_procfs_fstat(const struct file *filep, struct stat *buf);
static int vfs_procfs_truncate(struct file *filep, off_t length);
static int vfs_procfs_opendir(struct inode *mountpt, const char *relpath, struct fs_dirent_s **dir);
static int vfs_procfs_closedir(struct inode *mountpt, struct fs_dirent_s *dir);
static int vfs_procfs_readdir(struct inode *mountpt, struct fs_dirent_s *dir, struct dirent *entry);
static int vfs_procfs_rewinddir(struct inode *mountpt, struct fs_dirent_s *dir);
static int vfs_procfs_bind(struct inode *driver, const void *data, void **handle);
static int vfs_procfs_unbind(void *handle, struct inode **driver, unsigned int flags);
static int vfs_procfs_statfs(struct inode *mountpt, struct statfs *buf);
static int vfs_procfs_unlink(struct inode *mountpt, const char *relpath);
static int vfs_procfs_mkdir(struct inode *mountpt, const char *relpath, mode_t mode);
static int vfs_procfs_rmdir(struct inode *mountpt, const char *relpath);
static int vfs_procfs_rename(struct inode *mountpt, const char *oldrelpath, const char *newrelpath);
static int vfs_procfs_stat(struct inode *mountpt, const char *relpath, struct stat *buf);
static int vfs_procfs_chstat(struct inode *mountpt, const char *relpath, const struct stat *buf,
                             int flags);
static int vfs_procfs_fchstat(const struct file *filep, const struct stat *buf, int flags);
static ssize_t vfs_procfs_readlink(struct inode *mountpt, const char *relpath, char *buf,
                                   size_t bufsize);
static int vfs_procfs_symlink(struct inode *mountpt, const char *target, const char *link_relpath);
static int vfs_procfs_link(struct inode *mountpt, const char *target, const char *link_relpath);

const struct mountpt_operations procfs_operations = {
    vfs_procfs_open,      /* open */
    vfs_procfs_close,     /* close */
    vfs_procfs_read,      /* read */
    vfs_procfs_write,     /* write */
    vfs_procfs_seek,      /* seek */
    vfs_procfs_ioctl,     /* ioctl */
    NULL,                 /* mmap */
    NULL,                 /* poll */
    vfs_procfs_sync,      /* sync */
    vfs_procfs_dup,       /* dup */
    vfs_procfs_fstat,     /* fstat */
    vfs_procfs_fchstat,   /* fchstat */
    vfs_procfs_truncate,  /* truncate */
    vfs_procfs_opendir,   /* opendir */
    vfs_procfs_closedir,  /* closedir */
    vfs_procfs_readdir,   /* readdir */
    vfs_procfs_rewinddir, /* rewinddir */
    vfs_procfs_bind,      /* bind */
    vfs_procfs_unbind,    /* unbind */
    vfs_procfs_statfs,    /* statfs */
    vfs_procfs_unlink,    /* unlink */
    vfs_procfs_mkdir,     /* mkdir */
    vfs_procfs_rmdir,     /* rmdir */
    vfs_procfs_rename,    /* rename */
    vfs_procfs_stat,      /* stat */
    vfs_procfs_chstat,    /* chstat */
    vfs_procfs_readlink,  /* readlink */
    vfs_procfs_symlink,   /* symlink */
    vfs_procfs_link,      /* link */
};

static int vfs_procfs_open(struct file *filep, const char *relpath, int oflags, mode_t mode)
{
    struct vfs_procfs_file_s *pf = NULL;
    pf = (struct vfs_procfs_file_s *)calloc(1, sizeof(struct vfs_procfs_file_s));
    if (pf == NULL)
    {
        return -ENOMEM;
    }
    pf->file_path = strdup(relpath);
    if (pf->file_path == NULL)
    {
        free(pf);
        return -ENOMEM;
    }
    int ret = procfs_open(relpath, oflags, &pf->file);
    if (ret != 0 || pf->file == NULL)
    {
        free(pf->file_path);
        free(pf);
        return ret;
    }
    pf->refs = 1;
    filep->f_priv = pf;

    return ret;
}

static int vfs_procfs_close(struct file *filep)
{
    struct vfs_procfs_file_s *pf = NULL;
    pf = (struct vfs_procfs_file_s *)filep->f_priv;
    if (pf == NULL)
    {
        return -EINVAL;
    }
    pf->refs--;
    if (pf->refs == 0)
    {
        procfs_close(pf->file);
        free(pf->file_path);
        free(pf);
    }
    return 0;
}
static ssize_t vfs_procfs_read(struct file *filep, char *buffer, size_t buflen)
{
    struct vfs_procfs_file_s *pf = NULL;
    pf = (struct vfs_procfs_file_s *)filep->f_priv;
    if (pf == NULL)
    {
        return -EINVAL;
    }
    return procfs_read(pf->file, buffer, buflen);
}

static ssize_t vfs_procfs_write(struct file *filep, const char *buffer, size_t buflen)
{
    struct vfs_procfs_file_s *pf = NULL;
    pf = (struct vfs_procfs_file_s *)filep->f_priv;
    if (pf == NULL)
    {
        return -EINVAL;
    }
    return procfs_write(pf->file, buffer, buflen);
}

static off_t vfs_procfs_seek(struct file *filep, off_t offset, int whence)
{
    struct vfs_procfs_file_s *pf = NULL;
    pf = (struct vfs_procfs_file_s *)filep->f_priv;
    if (pf == NULL)
    {
        return -EINVAL;
    }
    return procfs_seek(pf->file, offset, whence);
}

static int vfs_procfs_ioctl(struct file *filep, int cmd, unsigned long arg)
{
    struct vfs_procfs_file_s *pf = NULL;
    int ret = 0;
    pf = (struct vfs_procfs_file_s *)filep->f_priv;
    if (pf == NULL)
    {
        return -EINVAL;
    }
    switch (cmd)
    {
    case FIOC_FILEPATH:
    {
        char *ptr = (char *)((uintptr_t)arg);
        ret = inode_getpath(filep->f_inode, ptr, PATH_MAX);

        if (ret < 0)
        {
            return ret;
        }
        strcat(ptr, pf->file_path);

        return 0;
    }
    default:
        return -ENOTTY;
    }
}

static int vfs_procfs_sync(struct file *filep)
{
    /* 不需要同步 */
    return 0;
}

static int vfs_procfs_dup(const struct file *oldp, struct file *newp)
{
    struct vfs_procfs_file_s *pf = NULL;
    pf = (struct vfs_procfs_file_s *)oldp->f_priv;
    if (pf == NULL)
    {
        return -EINVAL;
    }

    newp->f_priv = pf;
    pf->refs++;

    return 0;
}

static int vfs_procfs_fstat(const struct file *filep, struct stat *buf)
{
    struct vfs_procfs_file_s *pf = NULL;
    pf = (struct vfs_procfs_file_s *)filep->f_priv;
    if (pf == NULL)
    {
        return -EINVAL;
    }
    return procfs_fstat(pf->file, buf);
}

static int vfs_procfs_truncate(struct file *filep, off_t length)
{
    return -EACCES;
}

static int vfs_procfs_opendir(struct inode *mountpt, const char *relpath, struct fs_dirent_s **dir)
{
    struct vfs_procfs_dir_s *pdir = NULL;
    int ret = 0;
    pdir = (struct vfs_procfs_dir_s *)calloc(1, sizeof(struct vfs_procfs_dir_s));
    if (pdir == NULL)
    {
        return -ENOMEM;
    }
    ret = procfs_opendir(relpath, &pdir->dir);
    if (ret != 0)
    {
        free(pdir);
        return ret;
    }
    pdir->d_off = 0;
    *dir = &pdir->base;
    return 0;
}

static int vfs_procfs_closedir(struct inode *mountpt, struct fs_dirent_s *dir)
{
    struct vfs_procfs_dir_s *pdir = NULL;
    pdir = (struct vfs_procfs_dir_s *)dir;
    procfs_closedir(pdir->dir);
    free(pdir);
    return 0;
}

static int vfs_procfs_readdir(struct inode *mountpt, struct fs_dirent_s *dir, struct dirent *entry)
{
    struct vfs_procfs_dir_s *pdir = NULL;
    struct proc_dir_entry *proc_entry = NULL;
    pdir = (struct vfs_procfs_dir_s *)dir;
    proc_entry = procfs_readdir(pdir->dir);
    if (proc_entry == NULL)
    {
        return -ENOENT;
    }
    entry->d_ino = proc_entry->inode;

    if (IS_PROCFS_DIR(proc_entry))
    {
        entry->d_type = DT_DIR;
    }
    else if (IS_PROCFS_REG(proc_entry))
    {
        entry->d_type = DT_REG;
    }
    else if (IS_PROCFS_LNK(proc_entry))
    {
        entry->d_type = DT_LNK;
    }
    else
    {
        /* 其他类型的文件不支持 */
        entry->d_type = DT_UNKNOWN;
        return -EACCES;
    }

    strcpy(entry->d_name, proc_entry->name);
    entry->d_off = pdir->d_off++;
    entry->d_reclen = sizeof(struct dirent);

    if (IS_DYNAMIC_ENTRY(proc_entry))
    {
        proc_remove(proc_entry);
    }
    return 0;
}

static int vfs_procfs_rewinddir(struct inode *mountpt, struct fs_dirent_s *dir)
{
    struct vfs_procfs_dir_s *pdir = NULL;
    pdir = (struct vfs_procfs_dir_s *)dir;
    procfs_rewinddir(pdir->dir);
    pdir->d_off = 0;
    return 0;
}

static int vfs_procfs_bind(struct inode *driver, const void *data, void **handle)
{
    /* 不需要绑定 */
    *handle = NULL;
    return 0;
}

static int vfs_procfs_unbind(void *handle, struct inode **driver, unsigned int flags)
{
    /* 不需要解绑 */
    return 0;
}

static int vfs_procfs_statfs(struct inode *mountpt, struct statfs *buf)
{
    (void)mountpt;

    buf->f_type = PROC_SUPER_MAGIC; // 文件系统类型（魔数）
    buf->f_bsize = 4096;            // 块大小
    buf->f_blocks = 0;              // 总块数（procfs 没有真正的块）
    buf->f_bfree = 0;               // 可用块
    buf->f_bavail = 0;              // 用户可用块
    buf->f_files = 1000;            // 最大文件数（随便填个值）
    buf->f_ffree = 0;               // 空闲 inode
    buf->f_namelen = NAME_MAX;      // 最大文件名长度
    return 0;
}

static int vfs_procfs_unlink(struct inode *mountpt, const char *relpath)
{
    return -EACCES;
}

static int vfs_procfs_mkdir(struct inode *mountpt, const char *relpath, mode_t mode)
{
    return -EACCES;
}

static int vfs_procfs_rmdir(struct inode *mountpt, const char *relpath)
{
    return -EACCES;
}

static int vfs_procfs_rename(struct inode *mountpt, const char *oldrelpath, const char *newrelpath)
{
    return -EACCES;
}

static int vfs_procfs_stat(struct inode *mountpt, const char *relpath, struct stat *buf)
{
    (void)mountpt;
    return procfs_lstat(relpath, buf);
}

static int vfs_procfs_chstat(struct inode *mountpt, const char *relpath, const struct stat *buf,
                             int flags)
{
    return -EACCES;
}

static int vfs_procfs_fchstat(const struct file *filep, const struct stat *buf, int flags)
{
    return -EACCES;
}

static ssize_t vfs_procfs_readlink(struct inode *mountpt, const char *relpath, char *buf,
                                   size_t bufsize)
{
    (void)mountpt;
    return procfs_readlink(relpath, buf, bufsize);
}

static int vfs_procfs_symlink(struct inode *mountpt, const char *target, const char *link_relpath)
{
    return -EACCES;
}

static int vfs_procfs_link(struct inode *mountpt, const char *target, const char *link_relpath)
{
    return -ENOSYS;
}

static int procfs_init(void)
{
    int ret = vfs_mount(NULL, "/proc", "proc", 0, NULL);

    return ret;
}
INIT_EXPORT_SERVE_FS(procfs_init, "procfs init");
