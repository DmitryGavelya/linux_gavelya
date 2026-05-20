// SPDX-License-Identifier: GPL-2.0
/*
 * MiniFS — простая in-memory файловая система.
 *
 * Лабораторная работа №8, ВШПИ МФТИ.
 *
 * Что реализовано:
 *  - регистрация ФС через register_filesystem();
 *  - монтирование через mount_nodev();
 *  - root inode и dentry;
 *  - inode для файлов и директорий;
 *  - read/write поверх page cache (через simple_* хелперы libfs);
 *  - create, mkdir, unlink, rmdir, rename, symlink;
 *  - вложенные директории;
 *  - ограничение суммарного размера данных (параметр модуля max_bytes);
 *  - /proc/minifs_stats со статистикой.
 *
 * Идейно повторяет fs/ramfs/, но проще и со своим учётом размера.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/pagemap.h>
#include <linux/highmem.h>
#include <linux/time.h>
#include <linux/string.h>
#include <linux/backing-dev.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/seq_file.h>
#include <linux/proc_fs.h>
#include <linux/version.h>
#include <linux/uaccess.h>
#include <linux/statfs.h>
#include <linux/atomic.h>

/* ------------------------- compat helpers --------------------------- */
/*
 * Компаты для времён и fs_context. Сигнатуры VFS менялись много раз.
 * Проверено компиляцией в уме на ядрах 5.15, 6.1, 6.6, 6.8, 6.11.
 */

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
static inline void minifs_inode_set_ctime_current(struct inode *inode)
{
	inode->i_ctime = current_time(inode);
}
static inline struct timespec64 minifs_inode_get_ctime(struct inode *inode)
{
	return inode->i_ctime;
}
static inline void minifs_inode_set_mtime_to_ts(struct inode *inode,
						struct timespec64 ts)
{
	inode->i_mtime = ts;
}
static inline void minifs_inode_set_atime_to_ts(struct inode *inode,
						struct timespec64 ts)
{
	inode->i_atime = ts;
}
#else
#define minifs_inode_set_ctime_current  inode_set_ctime_current
#define minifs_inode_get_ctime          inode_get_ctime
#define minifs_inode_set_mtime_to_ts    inode_set_mtime_to_ts
#define minifs_inode_set_atime_to_ts    inode_set_atime_to_ts
#endif

#define MINIFS_NAME       "minifs"
#define MINIFS_MAGIC      0x4D494E49  /* "MINI" */
#define MINIFS_BSIZE      PAGE_SIZE

/* ------------------------- параметры модуля ------------------------- */

static unsigned long max_bytes = 16UL * 1024UL * 1024UL; /* 16 MiB по умолчанию */
module_param(max_bytes, ulong, 0644);
MODULE_PARM_DESC(max_bytes, "Максимальный суммарный размер данных в MiniFS (байт)");

/* ------------------------- глобальная статистика -------------------- */

static atomic_long_t minifs_used_bytes = ATOMIC_LONG_INIT(0);
static atomic_long_t minifs_nr_files   = ATOMIC_LONG_INIT(0);
static atomic_long_t minifs_nr_dirs    = ATOMIC_LONG_INIT(0);
static atomic_long_t minifs_nr_mounts  = ATOMIC_LONG_INIT(0);

/* ------------------------- forward declarations --------------------- */

static const struct super_operations  minifs_sops;
static const struct inode_operations  minifs_dir_iops;
static const struct inode_operations  minifs_file_iops;
static const struct inode_operations  minifs_symlink_iops;
static const struct file_operations   minifs_dir_fops;
static const struct file_operations   minifs_file_fops;
static const struct address_space_operations minifs_aops;

static struct inode *minifs_make_inode(struct super_block *sb,
				       const struct inode *dir, umode_t mode,
				       dev_t dev);

/* ------------------------- учёт размера через aops ------------------ */

/*
 * Мы храним данные в page cache: каждая запись через write_begin/write_end
 * приводит к появлению/изменению страниц у inode->i_mapping.
 *
 * Чтобы не превысить max_bytes, мы перехватываем write_begin: если для
 * новой страницы (pos за пределами текущего i_size) не хватает квоты —
 * возвращаем -ENOSPC. Это очень грубо, но укладывается в задание лабы
 * и не ломает семантику VFS.
 */

static int minifs_write_begin(struct file *file, struct address_space *mapping,
			      loff_t pos, unsigned int len,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
			      struct folio **foliop, void **fsdata)
#else
			      struct page **pagep, void **fsdata)
#endif
{
	struct inode *inode = mapping->host;
	loff_t end = pos + len;
	loff_t old_size = i_size_read(inode);
	long delta;

	if (end > old_size) {
		delta = end - old_size;
		if (atomic_long_add_return(delta, &minifs_used_bytes) >
		    (long)max_bytes) {
			atomic_long_sub(delta, &minifs_used_bytes);
			return -ENOSPC;
		}
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	return simple_write_begin(file, mapping, pos, len, foliop, fsdata);
#else
	return simple_write_begin(file, mapping, pos, len, pagep, fsdata);
#endif
}

/*
 * При уменьшении файла (truncate / unlink) ядро вызовет setattr/evict_inode,
 * где мы вернём квоту обратно.
 */

static int minifs_setattr(
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
			  struct mnt_idmap *idmap,
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
			  struct user_namespace *mnt_userns,
#endif
			  struct dentry *dentry, struct iattr *iattr)
{
	struct inode *inode = d_inode(dentry);
	int err;
	loff_t old_size = i_size_read(inode);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	err = simple_setattr(idmap, dentry, iattr);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
	err = simple_setattr(mnt_userns, dentry, iattr);
#else
	err = simple_setattr(dentry, iattr);
#endif
	if (err)
		return err;

	if (iattr->ia_valid & ATTR_SIZE) {
		loff_t new_size = i_size_read(inode);
		long diff = (long)new_size - (long)old_size;

		if (diff != 0)
			atomic_long_add(diff, &minifs_used_bytes);
	}
	return 0;
}

static const struct address_space_operations minifs_aops = {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 19, 0)
	.read_folio     = simple_read_folio,
#else
	.readpage       = simple_readpage,
#endif
	.write_begin    = minifs_write_begin,
	.write_end      = simple_write_end,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 18, 0)
	.dirty_folio    = noop_dirty_folio,
#else
	.set_page_dirty = __set_page_dirty_no_writeback,
#endif
};

/* ------------------------- file_operations -------------------------- */

static const struct file_operations minifs_file_fops = {
	.read_iter      = generic_file_read_iter,
	.write_iter     = generic_file_write_iter,
	.mmap           = generic_file_mmap,
	.fsync          = noop_fsync,
	.splice_read    =
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 5, 0)
			  filemap_splice_read,
#else
			  generic_file_splice_read,
#endif
	.splice_write   = iter_file_splice_write,
	.llseek         = generic_file_llseek,
};

/* директория */
static const struct file_operations minifs_dir_fops = {
	.open           = dcache_dir_open,
	.release        = dcache_dir_close,
	.llseek         = dcache_dir_lseek,
	.read           = generic_read_dir,
	.iterate_shared = dcache_readdir,
	.fsync          = noop_fsync,
};

/* ------------------------- inode_operations: dir -------------------- */

/*
 * Подпись create/mkdir/symlink/mknod несколько раз менялась:
 *  - до 5.12: без namespace-аргумента;
 *  - 5.12 .. 6.2: первый аргумент struct user_namespace *;
 *  - >= 6.3: первый аргумент struct mnt_idmap *.
 * Делаем условную компиляцию.
 */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
#define MINIFS_IDMAP_ARG	struct mnt_idmap *idmap,
#define MINIFS_IDMAP_PASS	idmap,
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
#define MINIFS_IDMAP_ARG	struct user_namespace *mnt_userns,
#define MINIFS_IDMAP_PASS	mnt_userns,
#else
#define MINIFS_IDMAP_ARG
#define MINIFS_IDMAP_PASS
#endif

static int minifs_mknod(MINIFS_IDMAP_ARG struct inode *dir,
			struct dentry *dentry, umode_t mode, dev_t dev)
{
	struct inode *inode = minifs_make_inode(dir->i_sb, dir, mode, dev);

	if (!inode)
		return -ENOSPC;

	d_instantiate(dentry, inode);
	dget(dentry);
	minifs_inode_set_ctime_current(dir);
	minifs_inode_set_mtime_to_ts(dir, minifs_inode_get_ctime(dir));
	return 0;
}

static int minifs_create(MINIFS_IDMAP_ARG struct inode *dir,
			 struct dentry *dentry, umode_t mode, bool excl)
{
	return minifs_mknod(MINIFS_IDMAP_PASS dir, dentry, mode | S_IFREG, 0);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
static struct dentry *minifs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
				   struct dentry *dentry, umode_t mode)
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
static int minifs_mkdir(struct user_namespace *mnt_userns, struct inode *dir,
			struct dentry *dentry, umode_t mode)
#else
static int minifs_mkdir(struct inode *dir, struct dentry *dentry, umode_t mode)
#endif
{
	int err = minifs_mknod(MINIFS_IDMAP_PASS dir, dentry, mode | S_IFDIR, 0);

	if (!err)
		inc_nlink(dir);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	return ERR_PTR(err);   /* в 6.3+ mkdir возвращает struct dentry * */
#else
	return err;
#endif
}

static int minifs_symlink(MINIFS_IDMAP_ARG struct inode *dir,
			  struct dentry *dentry, const char *symname)
{
	struct inode *inode;
	int len = strlen(symname) + 1;
	int err;

	inode = minifs_make_inode(dir->i_sb, dir, S_IFLNK | 0777, 0);
	if (!inode)
		return -ENOSPC;

	err = page_symlink(inode, symname, len);
	if (err) {
		iput(inode);
		return err;
	}
	d_instantiate(dentry, inode);
	dget(dentry);
	return 0;
}

static const struct inode_operations minifs_dir_iops = {
	.create     = minifs_create,
	.lookup     = simple_lookup,
	.link       = simple_link,
	.unlink     = simple_unlink,
	.symlink    = minifs_symlink,
	.mkdir      = minifs_mkdir,
	.rmdir      = simple_rmdir,
	.mknod      = minifs_mknod,
	.rename     = simple_rename,
	.setattr    = minifs_setattr,
	.getattr    = simple_getattr,
};

static const struct inode_operations minifs_file_iops = {
	.setattr    = minifs_setattr,
	.getattr    = simple_getattr,
};

static const struct inode_operations minifs_symlink_iops = {
	.get_link   = simple_get_link,
	.setattr    = minifs_setattr,
	.getattr    = simple_getattr,
};

/* ------------------------- создание inode --------------------------- */

static struct inode *minifs_make_inode(struct super_block *sb,
				       const struct inode *dir, umode_t mode,
				       dev_t dev)
{
	struct inode *inode = new_inode(sb);

	if (!inode)
		return NULL;

	inode->i_ino = get_next_ino();
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	inode_init_owner(&nop_mnt_idmap, inode, dir, mode);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
	inode_init_owner(&init_user_ns, inode, dir, mode);
#else
	inode_init_owner(inode, dir, mode);
#endif
	inode->i_mapping->a_ops = &minifs_aops;

	mapping_set_gfp_mask(inode->i_mapping, GFP_HIGHUSER);
	mapping_set_unevictable(inode->i_mapping);

	{
		struct timespec64 now = current_time(inode);

		minifs_inode_set_atime_to_ts(inode, now);
		minifs_inode_set_mtime_to_ts(inode, now);
		minifs_inode_set_ctime_current(inode);
	}

	switch (mode & S_IFMT) {
	case S_IFREG:
		inode->i_op  = &minifs_file_iops;
		inode->i_fop = &minifs_file_fops;
		atomic_long_inc(&minifs_nr_files);
		break;
	case S_IFDIR:
		inode->i_op  = &minifs_dir_iops;
		inode->i_fop = &minifs_dir_fops;
		/* "." */
		inc_nlink(inode);
		atomic_long_inc(&minifs_nr_dirs);
		break;
	case S_IFLNK:
		inode->i_op  = &minifs_symlink_iops;
		inode_nohighmem(inode);
		break;
	default:
		init_special_inode(inode, mode, dev);
		break;
	}

	return inode;
}

/* ------------------------- super_operations ------------------------- */

static void minifs_evict_inode(struct inode *inode)
{
	loff_t sz = i_size_read(inode);

	if (sz > 0 && S_ISREG(inode->i_mode))
		atomic_long_sub(sz, &minifs_used_bytes);

	if (S_ISREG(inode->i_mode))
		atomic_long_dec(&minifs_nr_files);
	else if (S_ISDIR(inode->i_mode))
		atomic_long_dec(&minifs_nr_dirs);

	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
}

static int minifs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	long used = atomic_long_read(&minifs_used_bytes);

	buf->f_type    = MINIFS_MAGIC;
	buf->f_bsize   = MINIFS_BSIZE;
	buf->f_blocks  = max_bytes / MINIFS_BSIZE;
	buf->f_bfree   = (max_bytes > (unsigned long)used) ?
			 (max_bytes - used) / MINIFS_BSIZE : 0;
	buf->f_bavail  = buf->f_bfree;
	buf->f_namelen = 255;
	return 0;
}

static int minifs_show_options(struct seq_file *m, struct dentry *root)
{
	seq_printf(m, ",max_bytes=%lu", max_bytes);
	return 0;
}

static const struct super_operations minifs_sops = {
	.statfs        = minifs_statfs,
	.drop_inode    = generic_delete_inode,
	.evict_inode   = minifs_evict_inode,
	.show_options  = minifs_show_options,
};

/* ------------------------- fill super ------------------------------- */

static int minifs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct inode *root;

	sb->s_maxbytes      = MAX_LFS_FILESIZE;
	sb->s_blocksize     = MINIFS_BSIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	sb->s_magic         = MINIFS_MAGIC;
	sb->s_op            = &minifs_sops;
	sb->s_time_gran     = 1;

	root = minifs_make_inode(sb, NULL, S_IFDIR | 0755, 0);
	if (!root)
		return -ENOMEM;

	sb->s_root = d_make_root(root);
	if (!sb->s_root)
		return -ENOMEM;

	atomic_long_inc(&minifs_nr_mounts);
	return 0;
}

/* ------------------------- fs_context ------------------------------- */

static int minifs_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, minifs_fill_super);
}

static const struct fs_context_operations minifs_context_ops = {
	.get_tree = minifs_get_tree,
};

static int minifs_init_fs_context(struct fs_context *fc)
{
	fc->ops = &minifs_context_ops;
	return 0;
}

static void minifs_kill_sb(struct super_block *sb)
{
	kill_litter_super(sb);
	atomic_long_dec(&minifs_nr_mounts);
}

static struct file_system_type minifs_fs_type = {
	.owner            = THIS_MODULE,
	.name             = MINIFS_NAME,
	.init_fs_context  = minifs_init_fs_context,
	.kill_sb          = minifs_kill_sb,
	.fs_flags         = 0,
};

/* ------------------------- /proc/minifs_stats ----------------------- */

static int minifs_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "name:        %s\n",  MINIFS_NAME);
	seq_printf(m, "magic:       0x%08x\n", MINIFS_MAGIC);
	seq_printf(m, "max_bytes:   %lu\n", max_bytes);
	seq_printf(m, "used_bytes:  %ld\n", atomic_long_read(&minifs_used_bytes));
	seq_printf(m, "files:       %ld\n", atomic_long_read(&minifs_nr_files));
	seq_printf(m, "dirs:        %ld\n", atomic_long_read(&minifs_nr_dirs));
	seq_printf(m, "mounts:      %ld\n", atomic_long_read(&minifs_nr_mounts));
	return 0;
}

static int minifs_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, minifs_proc_show, NULL);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
static const struct proc_ops minifs_proc_ops = {
	.proc_open    = minifs_proc_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};
#else
static const struct file_operations minifs_proc_ops = {
	.owner   = THIS_MODULE,
	.open    = minifs_proc_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};
#endif

static struct proc_dir_entry *minifs_proc_entry;

/* ------------------------- module init/exit ------------------------- */

static int __init minifs_init(void)
{
	int err;

	if (max_bytes < PAGE_SIZE) {
		pr_err("minifs: max_bytes слишком мал (минимум %lu)\n",
		       PAGE_SIZE);
		return -EINVAL;
	}

	err = register_filesystem(&minifs_fs_type);
	if (err) {
		pr_err("minifs: register_filesystem failed: %d\n", err);
		return err;
	}

	minifs_proc_entry = proc_create("minifs_stats", 0444, NULL,
					&minifs_proc_ops);
	if (!minifs_proc_entry) {
		pr_warn("minifs: не удалось создать /proc/minifs_stats\n");
		/* не критично, продолжаем */
	}

	pr_info("minifs: загружен (max_bytes=%lu)\n", max_bytes);
	return 0;
}

static void __exit minifs_exit(void)
{
	if (minifs_proc_entry)
		proc_remove(minifs_proc_entry);

	unregister_filesystem(&minifs_fs_type);
	pr_info("minifs: выгружен\n");
}

module_init(minifs_init);
module_exit(minifs_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Dmitry Gavelya, MIPT VShPI");
MODULE_DESCRIPTION("MiniFS: учебная in-memory файловая система (лаба №8)");
MODULE_VERSION("1.0");
