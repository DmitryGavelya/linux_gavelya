#include <linux/module.h>     /* module_init/exit, MODULE_* */
#include <linux/kernel.h>     /* pr_info */
#include <linux/init.h>       /* __init, __exit */
#include <linux/proc_fs.h>    /* proc_create, proc_remove */
#include <linux/seq_file.h>   /* seq_printf, single_open */
#include <linux/mm.h>         /* si_meminfo */
#include <linux/swap.h>
#include <linux/sched.h>      /* task_struct */
#include <linux/sched/signal.h> /* for_each_process */
#include <linux/utsname.h>    /* utsname() */
#include <linux/timekeeping.h> /* ktime_get_boottime_ts64 */

#define PROC_NAME "sysmon"

/* ------------------------------------------------------------------
 * sysmon_show -- вызывается каждый раз, когда кто-то делает
 * `cat /proc/sysmon`. Здесь мы собираем свежие данные и печатаем их
 * в seq_file. Если читать раз в секунду через watch -- получится
 * "монитор реального времени".
 * ------------------------------------------------------------------ */
static int sysmon_show(struct seq_file *m, void *v)
{
	struct sysinfo si;            /* для статистики памяти */
	struct timespec64 uptime;     /* uptime системы */
	struct new_utsname *uts;      /* hostname, версия ядра */
	struct task_struct *task;     /* для обхода процессов */
	unsigned long page_kb;
	unsigned int proc_count = 0;

	/* 1. Системная информация (имя ядра, hostname) */
	uts = utsname();

	/* 2. Сколько работает система */
	ktime_get_boottime_ts64(&uptime);

	/* 3. Информация о памяти.
	 *    si_meminfo заполняет struct sysinfo страницами.
	 *    Чтобы перевести в KiB, умножаем на размер страницы / 1024. */
	si_meminfo(&si);
	page_kb = si.mem_unit / 1024;
	if (page_kb == 0)
		page_kb = 1;

	seq_printf(m, "==================================================\n");
	seq_printf(m, "      sysmon -- system monitor                    \n");
	seq_printf(m, "==================================================\n");

	seq_printf(m, "\n[ SYSTEM ]\n");
	seq_printf(m, "  Hostname     : %s\n", uts->nodename);
	seq_printf(m, "  Kernel       : %s %s\n", uts->sysname, uts->release);
	seq_printf(m, "  Architecture : %s\n", uts->machine);
	seq_printf(m, "  Uptime       : %lld seconds\n",
		   (long long)uptime.tv_sec);
	seq_printf(m, "  CPUs online  : %u of %u\n",
		   num_online_cpus(), num_possible_cpus());

	seq_printf(m, "\n[ MEMORY ]\n");
	seq_printf(m, "  Total RAM  : %8lu MiB\n",
		   (si.totalram * page_kb) / 1024);
	seq_printf(m, "  Free  RAM  : %8lu MiB\n",
		   (si.freeram  * page_kb) / 1024);
	seq_printf(m, "  Used  RAM  : %8lu MiB\n",
		   ((si.totalram - si.freeram) * page_kb) / 1024);
	seq_printf(m, "  Buffers    : %8lu MiB\n",
		   (si.bufferram * page_kb) / 1024);
	seq_printf(m, "  Total swap : %8lu MiB\n",
		   (si.totalswap * page_kb) / 1024);
	seq_printf(m, "  Free  swap : %8lu MiB\n",
		   (si.freeswap  * page_kb) / 1024);

	/* процессы
	 *
	 * Считаем общее число процессов и выводим первые 15.
	 * Обход списка задач делается под rcu_read_lock(), потому что
	 * список процессов в ядре защищён RCU. Без блокировки task_struct
	 * может быть освобождён в момент чтения = kernel panic.
	 */
	seq_printf(m, "\n[ PROCESSES ]  (top 15 by PID)\n");
	seq_printf(m, "  %-6s %-6s %s\n", "PID", "PPID", "COMMAND");

	rcu_read_lock();
	for_each_process(task) {
		proc_count++;
		if (proc_count <= 15) {
			pid_t ppid = task->real_parent ?
				     task->real_parent->pid : 0;
			seq_printf(m, "  %-6d %-6d %s\n",
				   task->pid, ppid, task->comm);
		}
	}
	rcu_read_unlock();

	seq_printf(m, "\n  Total processes: %u\n", proc_count);
	seq_printf(m, "\n==================================================\n");

	return 0;
}

static int sysmon_open(struct inode *inode, struct file *file)
{
	return single_open(file, sysmon_show, NULL);
}

static const struct proc_ops sysmon_pops = {
	.proc_open    = sysmon_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int __init sysmon_init(void)
{
	struct proc_dir_entry *entry;

	entry = proc_create(PROC_NAME, 0444, NULL, &sysmon_pops);
	if (!entry) {
		pr_err("sysmon: failed to create /proc/%s\n", PROC_NAME);
		return -ENOMEM;
	}

	pr_info("sysmon: loaded. Try: cat /proc/%s\n", PROC_NAME);
	pr_info("sysmon: live view: watch -n 1 cat /proc/%s\n", PROC_NAME);
	return 0;
}

static void __exit sysmon_exit(void)
{
	remove_proc_entry(PROC_NAME, NULL);
	pr_info("sysmon: unloaded\n");
}

module_init(sysmon_init);
module_exit(sysmon_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Dmitry Gavelya");
MODULE_DESCRIPTION("Simple procfs system monitor for kernel course");
MODULE_VERSION("1.0");
