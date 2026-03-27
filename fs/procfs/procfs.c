/* B1C172A9-F6EB-A737-CD3A-CBCFCBDBE26B */

#include <errno.h>
#include <fcntl.h>
#include <fs/procfs.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* 全局根目录 */
static struct proc_dir_entry g_proc_root = {
    .name = "/",
    .mode = 0755 | S_IFDIR,
    .uid = 0,
    .gid = 0,
    .subdir = NULL,
    .parent = NULL,
    .proc_ops = NULL,
    .link = NULL,
    .get_link = NULL,
    .size = 0,
    .next = NULL,
};

static int g_inode_counter = 0;

/* 内部函数声明 */
static struct proc_dir_entry *resolve_link(struct proc_dir_entry *entry);

/* 释放目录项的资源 */
static void free_proc_entry(struct proc_dir_entry *entry);

/* 查找指定名称的子目录 */
static struct proc_dir_entry *find_proc_entry(struct proc_dir_entry *parent, const char *name)
{
    struct proc_dir_entry *entry;

    if (!parent)
    {
        parent = &g_proc_root;
    }
    if (!parent || !name)
    {
        return NULL;
    }

    for (entry = parent->subdir; entry; entry = entry->next)
    {
        if (strcmp(entry->name, name) == 0)
        {
            return entry;
        }
    }

    return NULL;
}

/* 查找指定路径的目录项 */
struct proc_dir_entry *find_entry_by_path(const char *path)
{
    if (!path)
    {
        return NULL;
    }

    if (strcmp(path, "/") == 0 || strcmp(path, "") == 0)
    {
        return &g_proc_root;
    }

    char *path_copy = strdup(path);
    if (!path_copy)
    {
        return NULL;
    }

    int ret;
    char *saveptr;
    char *token = strtok_r((path_copy[0] == '/') ? path_copy + 1 : path_copy, "/", &saveptr);
    struct proc_dir_entry *current = &g_proc_root;
    struct proc_dir_entry *found = NULL;

    while (token)
    {
        found = NULL;
        char *next = strtok_r(NULL, "/", &saveptr);

        if (strcmp(token, ".") == 0)
        {
            token = next;
            continue;
        }
        else if (strcmp(token, "..") == 0)
        {
            if (current->parent)
            {
                current = current->parent;
                token = next;
                found = current;
                continue;
            }
            return NULL;
        }

        /* 首先尝试在静态目录项中查找 */
        found = find_proc_entry(current, token);

        /* 如果没有找到静态项，并且当前目录有动态生成回调，尝试在动态项中查找 */
        if (!found && current->readdir_callback)
        {
            struct proc_dir_entry *dynamic_entry = NULL;
            void *iter_data = NULL;

            if (current->find_sub_callback)
            {
                /* 创建新的动态目录项 */
                dynamic_entry = calloc(1, sizeof(struct proc_dir_entry));
                ret = current->find_sub_callback(current, dynamic_entry, token);
                if (ret < 0)
                {
                    free(dynamic_entry);
                    break;
                }
                found = dynamic_entry;
                found->parent = current;
            }
            else
            {
                /* 迭代所有动态项并查找匹配项 */
                do
                {
                    /* 创建新的动态目录项 */
                    dynamic_entry = calloc(1, sizeof(struct proc_dir_entry));
                    if (!dynamic_entry)
                    {
                        break; /* 内存分配失败 */
                    }

                    /* 调用回调函数填充目录项 */
                    int ret = current->readdir_callback(current, dynamic_entry, &iter_data);
                    if (ret != 0 || !dynamic_entry->name)
                    {
                        proc_remove(dynamic_entry);
                        dynamic_entry = NULL;
                        break;
                    }

                    if (strcmp(dynamic_entry->name, token) == 0)
                    {
                        found = dynamic_entry;
                        /* 设置父目录关系 */
                        found->parent = current;
                        break;
                    }

                    proc_remove(dynamic_entry);
                    dynamic_entry = NULL;
                } while (1);

                /* 重置迭代状态 */
                if (!found && dynamic_entry)
                {
                    proc_remove(dynamic_entry);
                }

                /* 重置迭代状态 */
                current->release_callback(current, iter_data);
                iter_data = NULL;
            }
        }

        if (!found)
        {
            if (IS_DYNAMIC_ENTRY(current))
            {
                proc_remove(current);
            }
            free(path_copy);
            return NULL;
        }

        /* 如果父项是一个动态目录 */
        if (IS_DYNAMIC_ENTRY(current))
        {
            /* 断开其父子关系 */
            found->parent = NULL;
            for (struct proc_dir_entry **pp = &current->subdir; *pp; pp = &(*pp)->next)
            {
                if (*pp == found)
                {
                    *pp = found->next;
                    found->next = NULL;
                    break;
                }
            }

            /* 释放父动态目录项 */
            proc_remove(current);

            /* 将当前的孤立目录项转换为动态目录项以便后面单独释放 */
            found->flags |= PROC_ENTRY_DYNAMIC;
        }

        // 如果是符号链接，并且这是路径的最后一个组件
        if (IS_PROCFS_LNK(found) && next == NULL)
        {
            free(path_copy);
            return found; // 直接返回符号链接条目
        }

        // 如果是符号链接，需要解析它
        if (IS_PROCFS_LNK(found))
        {
            struct proc_dir_entry *target = resolve_link(found);

            /* 如果是动态生成的项，需要释放 */
            if (IS_DYNAMIC_ENTRY(found))
            {
                proc_remove(found);
            }
            if (!target)
            {
                free(path_copy);
                return NULL;
            }
            found = target;
        }

        if (!IS_PROCFS_DIR(found) && next)
        {
            /* 如果是动态生成的项，需要释放 */
            if (IS_DYNAMIC_ENTRY(found))
            {
                proc_remove(found);
            }
            free(path_copy);
            return NULL;
        }

        current = found;
        token = next;
    }

    free(path_copy);
    return found;
}

/* 创建新的proc_dir_entry */
static struct proc_dir_entry *alloc_proc_entry(const char *name, mode_t mode,
                                               struct proc_dir_entry *parent)
{
    struct proc_dir_entry *entry;

    entry = (struct proc_dir_entry *)calloc(1, sizeof(struct proc_dir_entry));
    if (!entry)
    {
        return NULL;
    }

    entry->name = strdup(name);
    if (!entry->name)
    {
        free(entry);
        return NULL;
    }

    /* 确保文件类型标志被保留 */
    entry->mode = mode;
    entry->parent = parent;
    entry->uid = 0;
    entry->gid = 0;
    entry->inode = g_inode_counter++;

    return entry;
}

/* 在父目录中添加子项 */
static void add_proc_entry(struct proc_dir_entry *parent, struct proc_dir_entry *child)
{
    if (!parent)
    {
        parent = &g_proc_root;
    }

    child->next = parent->subdir;
    parent->subdir = child;
    child->parent = parent;
}

/* 创建多级目录路径 */
static struct proc_dir_entry *create_proc_path(const char *path, struct proc_dir_entry *parent)
{
    char *path_copy, *dir_name, *next_dir;
    struct proc_dir_entry *current_dir = parent ? parent : &g_proc_root;
    struct proc_dir_entry *entry;

    if (!path)
    {
        return NULL;
    }

    /* 复制路径以便修改 */
    path_copy = strdup(path);
    if (!path_copy)
    {
        return NULL;
    }

    dir_name = path_copy;
    while (dir_name && *dir_name)
    {
        /* 查找下一个目录分隔符 */
        next_dir = strchr(dir_name, '/');
        if (next_dir)
        {
            *next_dir = '\0';
            next_dir++;
        }

        /* 跳过空目录名 */
        if (*dir_name == '\0')
        {
            dir_name = next_dir;
            continue;
        }

        /* 查找目录是否已存在 */
        entry = find_proc_entry(current_dir, dir_name);
        if (!entry)
        {
            /* 创建新目录 */
            entry = proc_mkdir(dir_name, current_dir);
            if (!entry)
            {
                free(path_copy);
                return NULL;
            }
        }
        else if (!IS_PROCFS_DIR(entry))
        {
            /* 如果存在但不是目录，返回错误 */
            free(path_copy);
            return NULL;
        }

        current_dir = entry;
        dir_name = next_dir;
    }

    free(path_copy);
    return current_dir;
}

struct proc_dir_entry *proc_mkdir(const char *name, struct proc_dir_entry *parent)
{
    return proc_create(name, 0755 | S_IFDIR, parent, NULL);
}

struct proc_dir_entry *proc_create(const char *name, mode_t mode, struct proc_dir_entry *parent,
                                   const struct proc_ops *proc_ops)
{
    struct proc_dir_entry *dir_entry = NULL, *file_entry;
    char *name_copy, *last_slash;
    mode_t final_mode = mode;

    if (!name)
    {
        return NULL;
    }
    if (proc_ops)
    {
        /* 根据操作接口调整权限位 */
        if (!proc_ops->proc_read)
        {
            final_mode &= ~0444; /* 移除所有读权限 */
        }
        if (!proc_ops->proc_write)
        {
            final_mode &= ~0222; /* 移除所有写权限 */
        }
    }

    if (!parent)
    {
        parent = &g_proc_root;
    }

    /* 复制名称以便修改 */
    name_copy = strdup(name);
    if (!name_copy)
    {
        return NULL;
    }

    /* 查找最后一个斜杠，分离目录路径和文件名 */
    last_slash = strrchr(name_copy, '/');
    if (last_slash)
    {
        *last_slash = '\0'; /* 分割目录路径和文件名 */

        /* 如果有目录路径，创建所有必要的目录 */
        if (name_copy[0] != '\0')
        {
            dir_entry = create_proc_path(name_copy, parent);
            if (!dir_entry)
            {
                free(name_copy);
                return NULL;
            }
            parent = dir_entry;
        }

        /* 使用最后一部分作为文件名 */
        name = last_slash + 1;
    }

    if ((final_mode & S_IFMT) == 0)
    {
        final_mode |= S_IFREG; /* 默认创建为常规文件 */
    }

    /* 创建文件 */
    file_entry = alloc_proc_entry(name, final_mode, parent);
    if (!file_entry)
    {
        free(name_copy);
        return NULL;
    }

    file_entry->proc_ops = proc_ops;
    add_proc_entry(parent, file_entry);

    free(name_copy);
    return file_entry;
}

static void free_proc_entry(struct proc_dir_entry *entry)
{
    if (!entry)
    {
        return;
    }

    if (entry->name)
    {
        free((void *)entry->name);
    }
    if (entry->link)
    {
        free(entry->link);
    }
    free(entry);
}

void proc_destory(const char *name)
{
    struct proc_dir_entry *entry;

    if (!name)
    {
        return;
    }

    entry = find_entry_by_path(name);
    if (entry)
    {
        proc_remove(entry);
    }
}

/* 递归删除目录项及其所有子项 */
void proc_remove(struct proc_dir_entry *entry)
{
    struct proc_dir_entry *next, *parent;
    struct proc_dir_entry **pp;

    if (!entry)
    {
        return;
    }

    /* 首先递归删除所有子项 */
    while (entry->subdir)
    {
        next = entry->subdir->next;
        proc_remove(entry->subdir);
        entry->subdir = next;
    }

    /* 从父目录的链表中移除 */
    parent = entry->parent;
    if (!parent && entry != &g_proc_root)
    {
        parent = &g_proc_root;
    }

    if (parent)
    {
        pp = &parent->subdir;
        while (*pp && *pp != entry)
        {
            pp = &(*pp)->next;
        }
        if (*pp)
        {
            *pp = entry->next;
        }
    }
    else if (entry == &g_proc_root)
    {
        g_proc_root = (struct proc_dir_entry){
            .name = "/",
            .mode = 0755 | S_IFDIR,
            .uid = 0,
            .gid = 0,
            .subdir = NULL,
            .parent = NULL,
            .proc_ops = NULL,
            .link = NULL,
            .get_link = NULL,
            .size = 0,
            .next = NULL,
        };
        return;
    }

    free_proc_entry(entry);
}

void procfs_cleanup(void)
{
    proc_remove(&g_proc_root);
}

/* 解析符号链接，返回目标目录项 */
static struct proc_dir_entry *resolve_link(struct proc_dir_entry *entry)
{
    if (!entry || !IS_PROCFS_LNK(entry))
    {
        return NULL;
    }

    const char *target = NULL;

    /* 处理动态链接 */
    if (entry->get_link)
    {
        char link_path_buffer[PATH_MAX];
        target = entry->get_link(entry, link_path_buffer);
    }
    else if (entry->link)
    {
        target = entry->link;
    }

    if (!target)
    {
        return NULL;
    }

    return find_entry_by_path(target);
}

/* 创建动态符号链接 */
struct proc_dir_entry *proc_dynamic_link(const char *name, struct proc_dir_entry *parent,
                                         const char *(*get_link)(struct proc_dir_entry *,
                                                                 char *buffer))
{
    struct proc_dir_entry *entry;

    if (!name || !get_link)
    {
        return NULL;
    }

    entry = proc_create(name, S_IFLNK | 0777, parent, NULL);
    if (!entry)
    {
        return NULL;
    }

    entry->get_link = get_link;
    return entry;
}

/* 填充动态目录项 */
int dynamic_entry_fill(struct proc_dir_entry *entry, const char *name, mode_t mode)
{
    if (!entry || !name)
    {
        return -EINVAL;
    }

    /* 设置名称 */
    entry->name = strdup(name);
    if (!entry->name)
    {
        return -ENOMEM;
    }

    /* 设置模式和标记位 */
    entry->mode = mode;
    entry->flags |= PROC_ENTRY_DYNAMIC;

    return 0;
}

/* 创建动态目录 */
struct proc_dir_entry *proc_dynamic_dir(
    const char *name, struct proc_dir_entry *parent,
    int (*find_sub_callback)(struct proc_dir_entry *, struct proc_dir_entry *, const char *),
    int (*readdir_callback)(struct proc_dir_entry *, struct proc_dir_entry *, void **),
    int (*release_callback)(struct proc_dir_entry *, void *), void *data)
{
    struct proc_dir_entry *entry;

    if (!name || !readdir_callback)
    {
        return NULL;
    }

    /* 创建目录项 */
    entry = proc_mkdir(name, parent);
    if (!entry)
    {
        return NULL;
    }

    /* 设置动态目录回调函数和数据 */
    entry->find_sub_callback = find_sub_callback;
    entry->readdir_callback = readdir_callback;
    entry->release_callback = release_callback;
    entry->readdir_data = data;

    return entry;
}

/* 文件系统操作接口实现 */
int procfs_open(const char *path, int flags, struct procfs_file **file)
{
    struct proc_dir_entry *entry;
    struct procfs_file *f;

    int ret = 0;
    int max_links = 8; /* 防止符号链接循环 */

    if (!path || !file)
    {
        return -EINVAL;
    }

    entry = find_entry_by_path(path);
    if (!entry)
    {
        return -ENOENT;
    }

    /* 解析符号链接 */
    while (IS_PROCFS_LNK(entry) && max_links > 0)
    {
        const char *target_path = NULL;
        struct proc_dir_entry *target = NULL;

        if (entry->get_link)
        {
            char link_path_buffer[PATH_MAX];
            target_path = entry->get_link(entry, link_path_buffer);
            if (!target_path)
            {
                return -ENOENT;
            }
            target = find_entry_by_path(target_path);
        }
        else if (entry->link)
        {
            target_path = entry->link;
            target = find_entry_by_path(target_path);
        }

        if (!target)
        {
            return -ENOENT;
        }
        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }
        entry = target;
        max_links--;
    }

    if (max_links == 0)
    {
        return -ELOOP; /* 符号链接太多 */
    }

    /* 确保是普通文件 */
    if (!IS_PROCFS_REG(entry))
    {
        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }
        return -EISDIR;
    }

    /* 检查文件权限 */
    if ((flags & O_ACCMODE) == O_RDONLY || (flags & O_ACCMODE) == O_RDWR)
    {
        /* 检查读权限 */
        if (!(entry->mode & 0444) || !entry->proc_ops->proc_read)
        {
            if (IS_DYNAMIC_ENTRY(entry))
            {
                proc_remove(entry);
            }
            return -EACCES;
        }
    }
    if ((flags & O_ACCMODE) == O_WRONLY || (flags & O_ACCMODE) == O_RDWR)
    {
        /* 检查写权限 */
        if (!(entry->mode & 0222) || !entry->proc_ops->proc_write)
        {
            if (IS_DYNAMIC_ENTRY(entry))
            {
                proc_remove(entry);
            }
            return -EACCES;
        }
    }

    f = malloc(sizeof(*f));
    if (!f)
    {
        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }
        return -ENOMEM;
    }

    f->entry = entry;
    f->pos = 0;
    f->flags = flags;
    f->private_data = NULL;

    /* 调用open方法 */
    if (entry->proc_ops && entry->proc_ops->proc_open)
    {
        ret = entry->proc_ops->proc_open(entry, &f->private_data);
        if (ret < 0)
        {
            free(f);
            return ret;
        }
    }

    *file = f;
    return 0;
}

int procfs_close(struct procfs_file *file)
{
    int ret = 0;

    if (!file)
    {
        return -EINVAL;
    }

    /* 调用release方法 */
    if (file->entry->proc_ops->proc_release)
    {
        ret = file->entry->proc_ops->proc_release(file->entry, file->private_data);
    }

    if (IS_DYNAMIC_ENTRY(file->entry))
    {
        proc_remove(file->entry);
    }

    free(file);
    return ret;
}

ssize_t procfs_read(struct procfs_file *file, char *buf, size_t size)
{
    ssize_t ret;

    if (!file || !buf)
    {
        return -EINVAL;
    }

    /* 检查读权限 */
    if (!(file->entry->mode & 0444) || !file->entry->proc_ops->proc_read)
    {
        return -EACCES;
    }

    ret = file->entry->proc_ops->proc_read(file->entry, file->private_data, buf, size, &file->pos);

    return ret;
}

ssize_t procfs_write(struct procfs_file *file, const char *buf, size_t size)
{
    ssize_t ret;
    struct proc_dir_entry *target_entry;

    if (!file || !buf)
    {
        return -EINVAL;
    }

    /* 如果是符号链接，获取目标文件 */
    target_entry = file->entry;
    while (IS_PROCFS_LNK(target_entry))
    {
        struct proc_dir_entry *next = find_entry_by_path(target_entry->link);
        if (!next)
        {
            return -ENOENT;
        }
        target_entry = next;
    }

    /* 检查写权限 */
    if (!(target_entry->mode & 0222) || !target_entry->proc_ops->proc_write)
    {
        return -EACCES;
    }

    ret =
        target_entry->proc_ops->proc_write(target_entry, file->private_data, buf, size, &file->pos);
    if (ret > 0)
    {
        /* 更新目标文件的大小 */
        off_t new_size = file->pos;
        if (new_size > target_entry->size)
        {
            target_entry->size = new_size;
        }
    }

    return ret;
}

off_t procfs_seek(struct procfs_file *file, off_t offset, int whence)
{
    off_t new_pos;

    if (!file)
    {
        return -EINVAL;
    }

    /* 获取当前文件大小 */
    if(file->entry->proc_ops->proc_get_size)
    {
        file->entry->size = file->entry->proc_ops->proc_get_size(file->entry);
    }
    off_t file_size = file->entry->size;

    switch (whence)
    {
    case SEEK_SET:
        new_pos = offset;
        break;
    case SEEK_CUR:
        new_pos = file->pos + offset;
        break;
    case SEEK_END:
        new_pos = file_size + offset;
        break;
    default:
        return -EINVAL;
    }

    /* 检查是否超出文件开头 */
    if (new_pos < 0)
    {
        return -EINVAL;
    }

    /* 允许定位到文件末尾或之后的位置 */
    file->pos = new_pos;
    return new_pos;
}

int procfs_opendir(const char *path, struct procfs_dir **dir)
{
    struct proc_dir_entry *entry;
    struct procfs_dir *d;
    int max_links = 8; /* 防止符号链接循环 */

    entry = find_entry_by_path(path);
    if (!entry)
    {
        return -ENOENT;
    }

    /* 解析符号链接 */
    while (IS_PROCFS_LNK(entry) && max_links > 0)
    {
        struct proc_dir_entry *target = NULL;

        if (entry->get_link)
        {
            char link_path_buffer[PATH_MAX];
            const char *target_path = entry->get_link(entry, link_path_buffer);
            if (!target_path)
            {
                if (IS_DYNAMIC_ENTRY(entry))
                {
                    proc_remove(entry);
                }
                return -ENOENT;
            }
            target = find_entry_by_path(target_path);
        }
        else if (entry->link)
        {
            target = find_entry_by_path(entry->link);
        }

        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }

        if (!target)
        {
            return -ENOENT;
        }
        entry = target;
        max_links--;
    }

    if (max_links == 0)
    {
        return -ELOOP; /* 符号链接太多 */
    }

    /* 检查是否为目录 */
    if (!IS_PROCFS_DIR(entry))
    {
        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }
        return -ENOTDIR;
    }

    d = calloc(1, sizeof(struct procfs_dir));
    if (!d)
    {
        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }
        return -ENOMEM;
    }

    d->entry = entry;
    d->current = entry->subdir;

    *dir = d;
    return 0;
}

int procfs_closedir(struct procfs_dir *dir)
{
    if (!dir)
    {
        return -EINVAL;
    }
    if (dir->entry->release_callback)
    {
        dir->entry->release_callback(dir->entry, dir->iter_data);
    }
    if (IS_DYNAMIC_ENTRY(dir->entry))
    {
        proc_remove(dir->entry);
    }
    free(dir);
    return 0;
}

struct proc_dir_entry *procfs_readdir(struct procfs_dir *dir)
{
    struct proc_dir_entry *entry;
    struct proc_dir_entry *dynamic_entry = NULL;

    if (!dir)
    {
        return NULL;
    }
    /* 读取静态目录项 */
    entry = dir->current;
    if (entry)
    {
        dir->current = entry->next;
    }
    /* 如果当前目录有动态生成回调函数 */
    else if (dir->entry->readdir_callback)
    {
        /* 创建新的动态目录项 */
        dynamic_entry = calloc(1, sizeof(struct proc_dir_entry));
        if (!dynamic_entry)
        {
            return NULL; /* 内存分配失败 */
        }

        /* 调用回调函数填充目录项 */
        int ret = dir->entry->readdir_callback(dir->entry, dynamic_entry, &dir->iter_data);
        if (ret == 0)
        {
            /* 检查目录项是否有效 */
            if (!dynamic_entry->name)
            {
                proc_remove(dynamic_entry);
                return NULL;
            }

            /* 设置父目录关系 */
            dynamic_entry->parent = dir->entry;

            /* 返回动态项 */
            return dynamic_entry;
        }
        else
        {
            /* 没有更多项或者出错，释放动态项 */
            proc_remove(dynamic_entry);
            return NULL;
        }
    }

    return entry;
}

int procfs_rewinddir(struct procfs_dir *dir)
{
    if (!dir)
    {
        return -EINVAL;
    }

    dir->current = dir->entry->subdir;

    /* 重置动态目录迭代状态 */
    if (dir->entry->readdir_callback)
    {
        /* 调用回调函数并传入临时对象以重置迭代状态 */
        dir->entry->release_callback(dir->entry, dir->iter_data);
        dir->iter_data = NULL;
    }

    return 0;
}

/* 计算目录中的条目数 */
static size_t count_dir_entries(struct proc_dir_entry *dir)
{
    size_t count = 0;
    struct proc_dir_entry *entry;

    /* 计算静态目录项 */
    for (entry = dir->subdir; entry; entry = entry->next)
    {
        count++;
    }

    /* 如果有动态目录生成回调，计算动态项数量 */
    if (dir->readdir_callback)
    {
        struct proc_dir_entry *dynamic_entry = NULL;
        void *iter_data = NULL;

        /* 迭代计算所有动态项 */
        do
        {
            /* 创建新的目录项供回调函数填充 */
            dynamic_entry = calloc(1, sizeof(struct proc_dir_entry));
            if (!dynamic_entry)
            {
                break; /* 内存分配失败 */
            }

            /* 调用回调函数填充目录项 */
            int ret = dir->readdir_callback(dir, dynamic_entry, &iter_data);
            if (ret != 0 || !dynamic_entry->name)
            {
                proc_remove(dynamic_entry);
                dynamic_entry = NULL;
                break;
            }

            count++;
            proc_remove(dynamic_entry);
            dynamic_entry = NULL;
        } while (1);

        if (dir->release_callback)
        {
            dir->release_callback(dir, iter_data);
            iter_data = NULL;
        }
    }

    return count;
}

int procfs_fstat(struct procfs_file *file, struct stat *buf)
{
    struct proc_dir_entry *entry;

    if (!file || !buf)
    {
        return -EINVAL;
    }

    entry = file->entry;
    memset(buf, 0, sizeof(struct stat));
    buf->st_uid = entry->uid;
    buf->st_gid = entry->gid;
    buf->st_nlink = 1;

    /* 根据文件类型设置模式 */
    if (entry->link || entry->get_link)
    {
        char link_path_buffer[PATH_MAX];
        buf->st_mode = S_IFLNK | 0777; /* 符号链接 */
        buf->st_size =
            entry->link ? strlen(entry->link)
                        : (entry->get_link ? strlen(entry->get_link(entry, link_path_buffer)) : 0);
    }
    else if (entry->proc_ops == NULL)
    {
        buf->st_mode = S_IFDIR | (entry->mode & 0777); /* 目录 */
        buf->st_size = count_dir_entries(entry) * sizeof(struct dirent);
    }
    else
    {
        buf->st_mode = S_IFREG | (entry->mode & 0777); /* 普通文件 */
        if(entry->proc_ops->proc_get_size)
        {
            entry->size = entry->proc_ops->proc_get_size(entry);
        }
        buf->st_size = entry->size;
    }

    return 0;
}

/* 不跟随符号链接的stat */
int procfs_lstat(const char *path, struct stat *st)
{
    struct proc_dir_entry *entry;

    if (!path || !st)
    {
        return -EINVAL;
    }

    entry = find_entry_by_path(path);
    if (!entry)
    {
        return -ENOENT;
    }

    memset(st, 0, sizeof(struct stat));
    st->st_uid = entry->uid;
    st->st_gid = entry->gid;
    st->st_nlink = 1;

    /* 根据文件类型设置模式 */
    if (entry->link || entry->get_link)
    {
        st->st_mode = S_IFLNK | 0777; /* 符号链接 */
        st->st_size = entry->link ? strlen(entry->link) : 0;
    }
    else if (entry->proc_ops == NULL)
    {
        st->st_mode = S_IFDIR | (entry->mode & 0777); /* 目录 */
        st->st_size = count_dir_entries(entry) * sizeof(struct dirent);
    }
    else
    {
        st->st_mode = S_IFREG | (entry->mode & 0777); /* 普通文件 */
        if(entry->proc_ops->proc_get_size)
        {
            entry->size = entry->proc_ops->proc_get_size(entry);
        }
        st->st_size = entry->size;
    }

    if (IS_DYNAMIC_ENTRY(entry))
    {
        proc_remove(entry);
    }

    return 0;
}

/* 跟随符号链接的stat */
int procfs_stat(const char *path, struct stat *st)
{
    struct proc_dir_entry *entry;
    int max_links = 8; /* 防止符号链接循环 */

    if (!path || !st)
    {
        return -EINVAL;
    }

    entry = find_entry_by_path(path);
    if (!entry)
    {
        return -ENOENT;
    }

    /* 解析符号链接 */
    while (IS_PROCFS_LNK(entry) && max_links > 0)
    {
        struct proc_dir_entry *target = resolve_link(entry);
        if (!target)
        {
            if (IS_DYNAMIC_ENTRY(entry))
            {
                proc_remove(entry);
            }
            return -ENOENT;
        }
        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }
        entry = target;
        max_links--;
    }

    if (max_links == 0)
    {
        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }
        return -ELOOP; /* 符号链接太多 */
    }

    memset(st, 0, sizeof(struct stat));
    st->st_uid = entry->uid;
    st->st_gid = entry->gid;
    st->st_nlink = 1;

    /* 根据文件类型设置模式 */
    if (entry->proc_ops == NULL)
    {
        st->st_mode = S_IFDIR | (entry->mode & 0777); /* 目录 */
        st->st_size = count_dir_entries(entry) * sizeof(struct dirent);
    }
    else
    {
        st->st_mode = S_IFREG | (entry->mode & 0777); /* 普通文件 */
        if(entry->proc_ops->proc_get_size)
        {
            entry->size = entry->proc_ops->proc_get_size(entry);
        }
        st->st_size = entry->size;
    }

    if (IS_DYNAMIC_ENTRY(entry))
    {
        proc_remove(entry);
    }

    return 0;
}

/* 创建静态符号链接 */
struct proc_dir_entry *proc_symlink(const char *name, struct proc_dir_entry *parent,
                                    const char *target)
{
    struct proc_dir_entry *entry;

    if (!name || !target)
    {
        return NULL;
    }

    entry = proc_create(name, S_IFLNK | 0777, parent, NULL);
    if (!entry)
    {
        return NULL;
    }

    entry->link = strdup(target);
    if (!entry->link)
    {
        proc_remove(entry);
        return NULL;
    }

    return entry;
}

/**
 * 读取符号链接的目标路径
 * @param path 符号链接的路径
 * @param buf 存储目标路径的缓冲区
 * @param size 缓冲区大小
 * @return 成功时返回写入的字节数，失败时返回负数错误码
 */
int procfs_readlink(const char *path, char *buf, size_t size)
{
    struct proc_dir_entry *entry = find_entry_by_path(path);
    if (!entry)
    {
        return -ENOENT;
    }

    if (!IS_PROCFS_LNK(entry))
    {
        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }
        return -EINVAL;
    }

    const char *target = NULL;
    if (entry->get_link)
    {
        char link_path_buffer[PATH_MAX];
        target = entry->get_link(entry, link_path_buffer);
    }
    else if (entry->link)
    {
        target = entry->link;
    }

    if (!target)
    {
        if (IS_DYNAMIC_ENTRY(entry))
        {
            proc_remove(entry);
        }
        return -EINVAL;
    }

    size_t target_len = strlen(target);
    if (target_len > size - 1)
    {
        target_len = size - 1;
    }

    memcpy(buf, target, target_len);
    buf[target_len] = '\0';

    if (IS_DYNAMIC_ENTRY(entry))
    {
        proc_remove(entry);
    }
    return target_len;
}

/* 初始化序列化缓冲区 */
int proc_seq_init(struct proc_seq_buf *seq, char *buf, size_t size, off_t *ppos)
{
    if (!seq || !buf || !ppos)
    {
        return -EINVAL;
    }

    seq->buf = buf;
    seq->size = size;
    seq->count = 0;
    seq->ppos = ppos;
    seq->overflow = 0;

    return 0;
}

/* 格式化打印到序列化缓冲区 */
int proc_seq_printf(struct proc_seq_buf *seq, const char *fmt, ...)
{
    va_list args;
    int len;

    if (!seq || !fmt)
    {
        return -EINVAL;
    }

    if (seq->overflow)
    {
        return 0; /* 已经发生溢出，不再继续写入 */
    }

    va_start(args, fmt);
    len = vsnprintf(seq->buf + seq->count, seq->size - seq->count, fmt, args);
    va_end(args);

    if (len < 0)
    {
        return len; /* 格式化错误 */
    }

    if (seq->count + len >= seq->size)
    {
        seq->overflow = 1;
        seq->count = seq->size;
        return 0;
    }

    seq->count += len;
    return len;
}

int proc_seq_write(struct proc_seq_buf *seq, const char *buff, size_t size)
{
    va_list args;
    int len;

    if (!seq || !buff)
    {
        return -EINVAL;
    }

    if (seq->overflow)
    {
        return 0; /* 已经发生溢出，不再继续写入 */
    }

    memcpy(seq->buf + seq->count, buff, size);

    len = size;

    if (seq->count + len >= seq->size)
    {
        seq->overflow = 1;
        seq->count = seq->size;
        return 0;
    }

    seq->count += len;
    return len;
}

int proc_seq_putc(struct proc_seq_buf *seq, const char chr)
{
    proc_seq_write(seq, &chr, 1);
    return chr;
}

/* 从序列化缓冲区读取数据 */
ssize_t proc_seq_read(struct proc_seq_buf *seq, char *buf, size_t size)
{
    size_t remaining;
    size_t to_read;

    if (!seq || !buf)
    {
        return -EINVAL;
    }

    if (*seq->ppos >= seq->count)
    {
        return 0; /* EOF */
    }

    remaining = seq->count - *seq->ppos;
    to_read = size < remaining ? size : remaining;

    memcpy(buf, seq->buf + *seq->ppos, to_read);
    *seq->ppos += to_read;

    return to_read;
}