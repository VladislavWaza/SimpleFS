#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include "simplefs.h"

static char *disk_name = "";
static unsigned long sb_first_sector = 1;
static unsigned long sb_second_sector = 256;
static unsigned int max_filename_len = 32;
static unsigned int max_file_sectors = 4;

module_param(disk_name, charp, 0444);
module_param(sb_first_sector, ulong, 0444);
module_param(sb_second_sector, ulong, 0444);
module_param(max_filename_len, uint, 0444);
module_param(max_file_sectors, uint, 0444);

static const struct super_operations sfs_super_ops;
static const struct inode_operations sfs_dir_inode_ops;
static const struct file_operations sfs_dir_fops;
static const struct file_operations sfs_file_fops;

#define FNV1A_OFFSET_BASIS  2166136261U
#define FNV1A_PRIME_VALUE   16777619U

static inline u32 sfs_hash_feed(u32 hash, const void *data, size_t len)
{
    const u8 *ptr = (const u8 *)data;
    while (len-- > 0) {
        hash *= FNV1A_PRIME_VALUE;
        hash ^= *ptr++;
    }
    return hash;
}

static inline u32 sfs_compute_hash(const void *buf, size_t sz)
{
    return sfs_hash_feed(FNV1A_OFFSET_BASIS, buf, sz);
}

static u32 sfs_calc_super_checksum(struct simplefs_super_disk *sb)
{
    __le32 saved = sb->checksum;
    u32 result;

    sb->checksum = 0;
    result = sfs_compute_hash(sb, sizeof(*sb));
    sb->checksum = saved;

    return result;
}

static inline bool sfs_is_reserved_sector(sector_t sec)
{
    return (sec == sb_first_sector) || (sec == sb_second_sector);
}

static bool sfs_range_conflicts_sb(sector_t start, u32 count)
{
    for (u32 i = 0; i < count; i++) {
        if (sfs_is_reserved_sector(start + i))
            return true;
    }
    return false;
}

static u64 sfs_calc_file_capacity(u64 total_sectors, u32 sectors_per_file)
{
    sector_t cur = 0;
    u64 cnt = 0;
    
    while (cur + sectors_per_file <= total_sectors) {
        if (sfs_is_reserved_sector(cur) ||
            sfs_range_conflicts_sb(cur, sectors_per_file)) {
            cur++;
            continue;
        }
        cnt++;
        cur += sectors_per_file;
    }
    return cnt;
}

static int sfs_read_sb_sector(struct super_block *sb, sector_t sec,
                              struct simplefs_super_disk *out)
{
    struct buffer_head *bh = sb_bread(sb, sec);
    if (!bh)
        return -EIO;

    memcpy(out, bh->b_data, sizeof(*out));
    brelse(bh);

    if (le32_to_cpu(out->magic) != SIMPLEFS_MAGIC)
        return 0;

    if (le32_to_cpu(out->checksum) != sfs_calc_super_checksum(out))
        return -EUCLEAN;

    if (le64_to_cpu(out->sb_first_sector) != sb_first_sector ||
        le64_to_cpu(out->sb_second_sector) != sb_second_sector)
        return -EINVAL;

    return 1;
}

static int sfs_write_sb_sector(struct super_block *sb, sector_t sec,
                               struct simplefs_super_disk *data)
{
    struct buffer_head *bh = sb_bread(sb, sec);
    if (!bh)
        return -EIO;

    lock_buffer(bh);
    memset(bh->b_data, 0, SIMPLEFS_SECTOR_SIZE);
    memcpy(bh->b_data, data, sizeof(*data));
    set_buffer_uptodate(bh);
    mark_buffer_dirty(bh);
    unlock_buffer(bh);
    sync_dirty_buffer(bh);
    brelse(bh);

    return 0;
}

static void sfs_init_superblock(struct simplefs_super_disk *sb, u64 disk_secs)
{
    memset(sb, 0, sizeof(*sb));
    sb->magic = cpu_to_le32(SIMPLEFS_MAGIC);
    sb->max_name_len = cpu_to_le32(max_filename_len);
    sb->file_sectors = cpu_to_le32(max_file_sectors);
    sb->disk_sectors = cpu_to_le64(disk_secs);
    sb->sb_first_sector = cpu_to_le64(sb_first_sector);
    sb->sb_second_sector = cpu_to_le64(sb_second_sector);
    sb->file_count = cpu_to_le64(
        sfs_calc_file_capacity(disk_secs, max_file_sectors));
    sb->checksum = cpu_to_le32(sfs_calc_super_checksum(sb));
}

static int sfs_load_superblock(struct super_block *sb,
                               struct simplefs_sb_info *sbi,
                               u64 disk_secs)
{
    struct simplefs_super_disk *backup;
    int primary_res, backup_res;
    int ret;

    backup = kmalloc(sizeof(*backup), GFP_KERNEL);
    if (!backup)
        return -ENOMEM;

    primary_res = sfs_read_sb_sector(sb, sb_first_sector, &sbi->disk_super);
    backup_res = sfs_read_sb_sector(sb, sb_second_sector, backup);

    if (primary_res < 0 && backup_res < 0) {
        ret = primary_res;
        goto out_free;
    }

    if (primary_res <= 0) {
        if (backup_res > 0) {
            sbi->disk_super = *backup;
        } else if (primary_res == 0 && backup_res == 0) {
            sfs_init_superblock(&sbi->disk_super, disk_secs);
        } else {
            ret = (primary_res < 0) ? primary_res : backup_res;
            goto out_free;
        }
    }

    ret = sfs_write_sb_sector(sb, sb_first_sector, &sbi->disk_super);
    if (ret)
        goto out_free;

    ret = sfs_write_sb_sector(sb, sb_second_sector, &sbi->disk_super);
    if (ret)
        goto out_free;

    sbi->file_count = le64_to_cpu(sbi->disk_super.file_count);
    sbi->disk_sectors = le64_to_cpu(sbi->disk_super.disk_sectors);
    sbi->file_sectors = le32_to_cpu(sbi->disk_super.file_sectors);
    sbi->max_name_len = le32_to_cpu(sbi->disk_super.max_name_len);
    
out_free:
    kfree(backup);
    return ret;
}

static int sfs_build_file_table(struct simplefs_sb_info *sbi)
{
    sector_t cur_sec = 0;
    u64 idx = 0;

    sbi->files = kvcalloc(sbi->file_count, sizeof(*sbi->files), GFP_KERNEL);
    if (!sbi->files && sbi->file_count)
        return -ENOMEM;

    while (cur_sec + sbi->file_sectors <= sbi->disk_sectors &&
           idx < sbi->file_count) {

        if (sfs_is_reserved_sector(cur_sec) ||
            sfs_range_conflicts_sb(cur_sec, sbi->file_sectors)) {
            cur_sec++;
            continue;
        }

        if (snprintf(sbi->files[idx].name, sizeof(sbi->files[idx].name),
                     "f%llu", (unsigned long long)idx + 1) > sbi->max_name_len)
            return -ENAMETOOLONG;

        sbi->files[idx].start_sector = cur_sec;
        sbi->files[idx].sectors = sbi->file_sectors;
        sbi->files[idx].ino = idx + 2;

        idx++;
        cur_sec += sbi->file_sectors;
    }

    return (idx == sbi->file_count) ? 0 : -EUCLEAN;
}

static struct inode *sfs_alloc_inode_obj(struct super_block *sb, 
                                          umode_t mode, u64 ino)
{
    struct inode *inode = new_inode(sb);
    if (!inode)
        return NULL;

    inode->i_ino = ino;
    inode->i_mode = mode;
    inode->i_uid = current_fsuid();
    inode->i_gid = current_fsgid();

    if (S_ISDIR(mode)) {
        inode->i_op = &sfs_dir_inode_ops;
        inode->i_fop = &sfs_dir_fops;
        set_nlink(inode, 2);
    } else {
        struct simplefs_sb_info *sbi = sb->s_fs_info;
        inode->i_fop = &sfs_file_fops;
        inode->i_size = (loff_t)sbi->file_sectors * SIMPLEFS_SECTOR_SIZE;
        set_nlink(inode, 1);
    }

    return inode;
}

static struct dentry *sfs_lookup_entry(struct inode *dir, struct dentry *dentry,
                                        unsigned int flags)
{
    struct simplefs_sb_info *sbi = dir->i_sb->s_fs_info;
    u64 i;

    for (i = 0; i < sbi->file_count; i++) {
        if (dentry->d_name.len == strlen(sbi->files[i].name) &&
            !memcmp(dentry->d_name.name, sbi->files[i].name,
                    dentry->d_name.len)) {

            struct inode *inode = sfs_alloc_inode_obj(dir->i_sb,
                                                       S_IFREG | 0666,
                                                       sbi->files[i].ino);
            if (!inode)
                return ERR_PTR(-ENOMEM);

            inode->i_private = &sbi->files[i];
            d_add(dentry, inode);
            return NULL;
        }
    }

    d_add(dentry, NULL);
    return NULL;
}

static int sfs_iterate_dir(struct file *file, struct dir_context *ctx)
{
    struct simplefs_sb_info *sbi = file_inode(file)->i_sb->s_fs_info;
    u64 i;

    if (!dir_emit_dots(file, ctx))
        return 0;

    for (i = ctx->pos - 2; i < sbi->file_count; i++) {
        struct simplefs_file_info *finfo = &sbi->files[i];
        if (!dir_emit(ctx, finfo->name, strlen(finfo->name),
                      finfo->ino, DT_REG))
            return 0;
        ctx->pos = i + 3;
    }

    return 0;
}

static ssize_t sfs_file_read(struct file *file, char __user *buf,
                             size_t len, loff_t *ppos)
{
    struct inode *inode = file_inode(file);
    struct simplefs_file_info *finfo = inode->i_private;
    loff_t fsize = (loff_t)finfo->sectors * SIMPLEFS_SECTOR_SIZE;
    size_t done = 0;

    if (*ppos >= fsize)
        return 0;
    if (len > fsize - *ppos)
        len = fsize - *ppos;

    while (done < len) {
        struct buffer_head *bh;
        loff_t pos = *ppos;
        sector_t sec = finfo->start_sector + pos / SIMPLEFS_SECTOR_SIZE;
        unsigned int off = pos % SIMPLEFS_SECTOR_SIZE;
        size_t chunk = min_t(size_t, len - done,
                             SIMPLEFS_SECTOR_SIZE - off);

        bh = sb_bread(inode->i_sb, sec);
        if (!bh)
            return done ? done : -EIO;

        if (copy_to_user(buf + done, bh->b_data + off, chunk)) {
            brelse(bh);
            return done ? done : -EFAULT;
        }

        brelse(bh);
        *ppos += chunk;
        done += chunk;
    }

    return done;
}

static ssize_t sfs_file_write(struct file *file, const char __user *buf,
                              size_t len, loff_t *ppos)
{
    struct inode *inode = file_inode(file);
    struct simplefs_file_info *finfo = inode->i_private;
    loff_t fsize = (loff_t)finfo->sectors * SIMPLEFS_SECTOR_SIZE;
    size_t done = 0;

    if (*ppos >= fsize)
        return 0;
    if (len > fsize - *ppos)
        len = fsize - *ppos;

    while (done < len) {
        struct buffer_head *bh;
        loff_t pos = *ppos;
        sector_t sec = finfo->start_sector + pos / SIMPLEFS_SECTOR_SIZE;
        unsigned int off = pos % SIMPLEFS_SECTOR_SIZE;
        size_t chunk = min_t(size_t, len - done,
                             SIMPLEFS_SECTOR_SIZE - off);

        bh = sb_bread(inode->i_sb, sec);
        if (!bh)
            return done ? done : -EIO;

        lock_buffer(bh);
        if (copy_from_user(bh->b_data + off, buf + done, chunk)) {
            unlock_buffer(bh);
            brelse(bh);
            return done ? done : -EFAULT;
        }
        set_buffer_uptodate(bh);
        mark_buffer_dirty(bh);
        unlock_buffer(bh);
        sync_dirty_buffer(bh);
        brelse(bh);

        *ppos += chunk;
        done += chunk;
    }

    return done;
}

static int sfs_zero_one_sector(struct super_block *sb, sector_t sec)
{
    struct buffer_head *bh = sb_bread(sb, sec);
    if (!bh)
        return -EIO;

    lock_buffer(bh);
    memset(bh->b_data, 0, SIMPLEFS_SECTOR_SIZE);
    set_buffer_uptodate(bh);
    mark_buffer_dirty(bh);
    unlock_buffer(bh);
    sync_dirty_buffer(bh);
    brelse(bh);

    return 0;
}

static int sfs_zero_one_file(struct super_block *sb,
                             struct simplefs_file_info *finfo)
{
    for (u32 i = 0; i < finfo->sectors; i++) {
        int ret = sfs_zero_one_sector(sb, finfo->start_sector + i);
        if (ret)
            return ret;
    }
    return 0;
}

static int sfs_zero_all_files(struct super_block *sb)
{
    struct simplefs_sb_info *sbi = sb->s_fs_info;
    for (u64 i = 0; i < sbi->file_count; i++) {
        int ret = sfs_zero_one_file(sb, &sbi->files[i]);
        if (ret)
            return ret;
    }
    return 0;
}

static int sfs_calc_file_hash(struct super_block *sb,
                               struct simplefs_file_info *finfo,
                               u32 *out_hash)
{
    *out_hash = FNV1A_OFFSET_BASIS;

    for (u32 i = 0; i < finfo->sectors; i++) {
        struct buffer_head *bh = sb_bread(sb, finfo->start_sector + i);
        if (!bh)
            return -EIO;
        *out_hash = sfs_hash_feed(*out_hash, bh->b_data, SIMPLEFS_SECTOR_SIZE);
        brelse(bh);
    }
    return 0;
}

static long sfs_ioctl_get_hashes(struct super_block *sb, unsigned long arg)
{
    struct simplefs_sb_info *sbi = sb->s_fs_info;
    struct simplefs_ioctl_hash_entry __user *user_entries;
    struct simplefs_ioctl_hashes request;
    int ret;

    if (copy_from_user(&request, (void __user *)arg, sizeof(request)))
        return -EFAULT;

    user_entries = (struct simplefs_ioctl_hash_entry __user *)
                    (unsigned long)request.entries;
    request.count = (u32)sbi->file_count;

    for (u64 i = 0; i < sbi->file_count && i < request.capacity; i++) {
        struct simplefs_ioctl_hash_entry entry = {0};

        snprintf(entry.name, sizeof(entry.name), "%s", sbi->files[i].name);
        entry.start_sector = sbi->files[i].start_sector;
        entry.sectors = sbi->files[i].sectors;

        ret = sfs_calc_file_hash(sb, &sbi->files[i], &entry.hash);
        if (ret)
            return ret;

        if (copy_to_user(&user_entries[i], &entry, sizeof(entry)))
            return -EFAULT;
    }

    if (copy_to_user((void __user *)arg, &request, sizeof(request)))
        return -EFAULT;

    return 0;
}

static long sfs_ioctl_get_mapping(struct super_block *sb, unsigned long arg)
{
    struct simplefs_sb_info *sbi = sb->s_fs_info;
    struct simplefs_ioctl_mapping map;

    if (copy_from_user(&map, (void __user *)arg, sizeof(map)))
        return -EFAULT;

    map.name[NAME_MAX] = '\0';

    for (u64 i = 0; i < sbi->file_count; i++) {
        if (strcmp(map.name, sbi->files[i].name))
            continue;

        map.start_sector = sbi->files[i].start_sector;
        map.sectors = sbi->files[i].sectors;
        map.reserved = 0;

        if (copy_to_user((void __user *)arg, &map, sizeof(map)))
            return -EFAULT;
        return 0;
    }

    return -ENOENT;
}

static long sfs_file_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct super_block *sb = file_inode(file)->i_sb;

    switch (cmd) {
    case SIMPLEFS_IOCTL_ZERO:
        return sfs_zero_all_files(sb);

    case SIMPLEFS_IOCTL_ERASE:
        {
            struct simplefs_sb_info *sbi = sb->s_fs_info;
            int ret = sfs_zero_all_files(sb);
            if (ret)
                return ret;
            ret = sfs_zero_one_sector(sb,
                        le64_to_cpu(sbi->disk_super.sb_first_sector));
            if (ret)
                return ret;
            return sfs_zero_one_sector(sb,
                        le64_to_cpu(sbi->disk_super.sb_second_sector));
        }

    case SIMPLEFS_IOCTL_HASHES:
        return sfs_ioctl_get_hashes(sb, arg);

    case SIMPLEFS_IOCTL_MAPPING:
        return sfs_ioctl_get_mapping(sb, arg);

    default:
        return -ENOTTY;
    }
}

static void sfs_put_super(struct super_block *sb)
{
    struct simplefs_sb_info *sbi = sb->s_fs_info;
    kvfree(sbi->files);
    kfree(sbi);
}

static int sfs_fill_super(struct super_block *sb, void *data, int silent)
{
    struct simplefs_sb_info *sbi;
    struct inode *root_inode;
    u64 disk_total_sectors;
    int ret;

    if (sb_first_sector == sb_second_sector || !max_file_sectors ||
        max_filename_len < 2 || max_filename_len > NAME_MAX)
        return -EINVAL;

    if (!sb_set_blocksize(sb, SIMPLEFS_SECTOR_SIZE))
        return -EINVAL;

    disk_total_sectors = bdev_nr_bytes(sb->s_bdev) / SIMPLEFS_SECTOR_SIZE;

    if (sb_first_sector >= disk_total_sectors ||
        sb_second_sector >= disk_total_sectors)
        return -EINVAL;

    sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
    if (!sbi)
        return -ENOMEM;

    sb->s_magic = SIMPLEFS_MAGIC;
    sb->s_op = &sfs_super_ops;
    sb->s_fs_info = sbi;

    ret = sfs_load_superblock(sb, sbi, disk_total_sectors);
    if (ret)
        goto err_cleanup;

    ret = sfs_build_file_table(sbi);
    if (ret)
        goto err_cleanup;

    root_inode = sfs_alloc_inode_obj(sb, S_IFDIR | 0755, 1);
    if (!root_inode) {
        ret = -ENOMEM;
        goto err_cleanup;
    }

    sb->s_root = d_make_root(root_inode);
    if (!sb->s_root) {
        ret = -ENOMEM;
        goto err_cleanup;
    }

    return 0;

err_cleanup:
    kvfree(sbi->files);
    kfree(sbi);
    sb->s_fs_info = NULL;
    return ret;
}

static struct dentry *sfs_mount_fs(struct file_system_type *type, int flags,
                                   const char *dev_name, void *data)
{
    if (disk_name && disk_name[0])
        dev_name = disk_name;
    return mount_bdev(type, flags, dev_name, data, sfs_fill_super);
}

static const struct super_operations sfs_super_ops = {
    .put_super = sfs_put_super,
    .drop_inode = generic_delete_inode,
};

static const struct inode_operations sfs_dir_inode_ops = {
    .lookup = sfs_lookup_entry,
};

static const struct file_operations sfs_dir_fops = {
    .owner = THIS_MODULE,
    .iterate_shared = sfs_iterate_dir,
    .unlocked_ioctl = sfs_file_ioctl,
    .llseek = generic_file_llseek,
};

static const struct file_operations sfs_file_fops = {
    .owner = THIS_MODULE,
    .read = sfs_file_read,
    .write = sfs_file_write,
    .unlocked_ioctl = sfs_file_ioctl,
    .llseek = generic_file_llseek,
};

static struct file_system_type sfs_filesystem_type = {
    .owner = THIS_MODULE,
    .name = SIMPLEFS_NAME,
    .mount = sfs_mount_fs,
    .kill_sb = kill_block_super,
    .fs_flags = FS_REQUIRES_DEV,
};

static int __init sfs_module_init(void)
{
    BUILD_BUG_ON(sizeof(struct simplefs_super_disk) != SIMPLEFS_SECTOR_SIZE);
    return register_filesystem(&sfs_filesystem_type);
}

static void __exit sfs_module_exit(void)
{
    unregister_filesystem(&sfs_filesystem_type);
}

module_init(sfs_module_init);
module_exit(sfs_module_exit);

MODULE_LICENSE("GPL");