#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/completion.h>
#include <linux/list.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Student");
MODULE_DESCRIPTION("Telegram FS Kernel Module Proxy");
MODULE_VERSION("1.0");

#define REQ_READ  1
#define REQ_WRITE 2
#define MAX_DATA_SIZE 512

// Структуры для протокола взаимодействия Kernel <-> User
struct telegram_req {
    uint32_t req_id;
    uint32_t type;
    uint32_t chat_id;
    uint32_t data_len;
    char data[MAX_DATA_SIZE];
};

struct telegram_resp {
    uint32_t req_id;
    int32_t status;
    uint32_t data_len;
    char data[MAX_DATA_SIZE];
};

// Внутреннее представление запроса в ядре
struct k_req_node {
    struct telegram_req req;
    struct telegram_resp resp;
    struct list_head list;
    struct completion done;
};

#define MINOR_CTL  0
#define MINOR_CHAT1 1
#define MINOR_CHAT2 2
#define MINOR_CHAT3 3

static dev_t dev_num;
static struct cdev telegram_cdev;
static struct class *telegram_class = NULL;

static DEFINE_MUTEX(queue_lock);
static LIST_HEAD(req_queue);
static LIST_HEAD(pending_queue);
static DECLARE_WAIT_QUEUE_HEAD(ctl_wait_queue);

static int daemon_present = 0;
static uint32_t global_req_id = 0;

// Универсальный обработчик отправки запроса в Userspace daemon
static int send_request_to_daemon(uint32_t type, uint32_t chat_id, const char *write_data, uint32_t write_len, struct telegram_resp *out_resp) {
    struct k_req_node kreq;
    int ret;

    mutex_lock(&queue_lock);
    if (!daemon_present) {
        mutex_unlock(&queue_lock);
        return -ENOTCONN;
    }

    // Инициализируем узел запроса
    init_completion(&kreq.done);
    kreq.req.req_id = ++global_req_id;
    kreq.req.type = type;
    kreq.req.chat_id = chat_id;
    kreq.req.data_len = write_len;
    if (write_data && write_len > 0) {
        memcpy(kreq.req.data, write_data, write_len);
    }

    list_add_tail(&kreq.list, &req_queue);
    mutex_unlock(&queue_lock);

    wake_up_interruptible(&ctl_wait_queue);

    ret = wait_for_completion_interruptible(&kreq.done);
    if (ret) {
        mutex_lock(&queue_lock);
        list_del(&kreq.list);
        mutex_unlock(&queue_lock);
        return -EINTR;
    }

    memcpy(out_resp, &kreq.resp, sizeof(struct telegram_resp));
    return kreq.resp.status;
}


static int chat_open(struct inode *inode, struct file *file) {
    int minor = iminor(inode);
    if (minor < MINOR_CHAT1 || minor > MINOR_CHAT3) return -ENODEV;
    return 0;
}

static ssize_t chat_read(struct file *file, char __user *buf, size_t count, loff_t *ppos) {
    int minor = iminor(file_inode(file));
    struct telegram_resp resp;
    int ret;

    if (*ppos > 0) return 0; // EOF для утилиты cat

    ret = send_request_to_daemon(REQ_READ, minor, NULL, 0, &resp);
    if (ret < 0) return ret;

    if (resp.data_len > count) resp.data_len = count;

    if (copy_to_user(buf, resp.data, resp.data_len)) return -EFAULT;

    *ppos += resp.data_len;
    return resp.data_len;
}

static ssize_t chat_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos) {
    int minor = iminor(file_inode(file));
    struct telegram_resp resp;
    char k_buf[MAX_DATA_SIZE];
    int ret;

    if (count >= MAX_DATA_SIZE) return -EINVAL; // Ошибка: слишком длинное сообщение

    if (copy_from_user(k_buf, buf, count)) return -EFAULT;
    k_buf[count] = '\0';

    ret = send_request_to_daemon(REQ_WRITE, minor, k_buf, count, &resp);
    if (ret < 0) return ret;

    return count;
}

static int chat_release(struct inode *inode, struct file *file) {
    return 0;
}

static int ctl_open(struct inode *inode, struct file *file) {
    mutex_lock(&queue_lock);
    if (daemon_present) {
        mutex_unlock(&queue_lock);
        return -EBUSY; // Разрешаем запуск только одного экземпляра сервера
    }
    daemon_present = 1;
    mutex_unlock(&queue_lock);
    return 0;
}

static ssize_t ctl_read(struct file *file, char __user *buf, size_t count, loff_t *ppos) {
    struct k_req_node *kreq;
    int ret;

    if (count < sizeof(struct telegram_req)) return -EINVAL;

    // Ждем появления запроса в очереди от VFS
    ret = wait_event_interruptible(ctl_wait_queue, !list_empty(&req_queue) || !daemon_present);
    if (ret) return ret;

    mutex_lock(&queue_lock);
    if (!daemon_present) {
        mutex_unlock(&queue_lock);
        return -ESHUTDOWN;
    }

    kreq = list_first_entry(&req_queue, struct k_req_node, list);
    list_move_tail(&kreq->list, &pending_queue); // Переносим в список ожидающих ответа
    mutex_unlock(&queue_lock);

    if (copy_to_user(buf, &kreq->req, sizeof(struct telegram_req))) return -EFAULT;

    return sizeof(struct telegram_req);
}

static ssize_t ctl_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos) {
    struct telegram_resp u_resp;
    struct k_req_node *kreq, *tmp;
    int found = 0;

    if (count < sizeof(struct telegram_resp)) return -EINVAL;

    if (copy_from_user(&u_resp, buf, sizeof(struct telegram_resp))) return -EFAULT;

    mutex_lock(&queue_lock);
    list_for_each_entry_safe(kreq, tmp, &pending_queue, list) {
        if (kreq->req.req_id == u_resp.req_id) {
            memcpy(&kreq->resp, &u_resp, sizeof(struct telegram_resp));
            list_del(&kreq->list);
            complete(&kreq->done); // Пробуждаем поток VFS (например, cat или echo)
            found = 1;
            break;
        }
    }
    mutex_unlock(&queue_lock);

    return found ? sizeof(struct telegram_resp) : -ENOENT;
}

static int ctl_release(struct inode *inode, struct file *file) {
    struct k_req_node *kreq, *tmp;

    mutex_lock(&queue_lock);
    daemon_present = 0;

    // Принудительно завершаем все зависшие запросы, если сервер отключился
    list_for_each_entry_safe(kreq, tmp, &req_queue, list) {
        list_del(&kreq->list);
        kreq->resp.status = -ENOTCONN;
        complete(&kreq->done);
    }
    list_for_each_entry_safe(kreq, tmp, &pending_queue, list) {
        list_del(&kreq->list);
        kreq->resp.status = -ENOTCONN;
        complete(&kreq->done);
    }
    mutex_unlock(&queue_lock);

    return 0;
}

// Маршрутизация операций в зависимости от Minor-номера
static const struct file_operations telegram_fops = {
    .owner   = THIS_MODULE,
    .open    = ctl_open, // По умолчанию, переопределим внутри динамически
    .read    = ctl_read,
    .write   = ctl_write,
    .release = ctl_release,
};

static int telegram_open_router(struct inode *inode, struct file *file) {
    int minor = iminor(inode);
    if (minor == MINOR_CTL) {
        file->f_op = &telegram_fops;
        return ctl_open(inode, file);
    } else if (minor >= MINOR_CHAT1 && minor <= MINOR_CHAT3) {
        static const struct file_operations chat_fops = {
            .owner   = THIS_MODULE,
            .open    = chat_open,
            .read    = chat_read,
            .write   = chat_write,
            .release = chat_release,
        };
        file->f_op = &chat_fops;
        return chat_open(inode, file);
    }
    return -ENODEV;
}

static const struct file_operations router_fops = {
    .owner = THIS_MODULE,
    .open  = telegram_open_router,
};

static int __init telegram_fs_init(void) {
    if (alloc_chrdev_region(&dev_num, 0, 4, "telegram") < 0) return -1;

    cdev_init(&telegram_cdev, &router_fops);
    if (cdev_add(&telegram_cdev, dev_num, 4) < 0) goto unreg_region;

    telegram_class = class_create("telegram");
    if (IS_ERR(telegram_class)) goto del_cdev;

    // Автоматическое создание файлов в /dev/
    device_create(telegram_class, NULL, MKDEV(MAJOR(dev_num), MINOR_CTL), NULL, "telegram_ctl");
    device_create(telegram_class, NULL, MKDEV(MAJOR(dev_num), MINOR_CHAT1), NULL, "telegram/chat_1");
    device_create(telegram_class, NULL, MKDEV(MAJOR(dev_num), MINOR_CHAT2), NULL, "telegram/chat_2");
    device_create(telegram_class, NULL, MKDEV(MAJOR(dev_num), MINOR_CHAT3), NULL, "telegram/chat_3");

    pr_info("telegram_fs: Loaded successfully. API nodes created.\n");
    return 0;

del_cdev:
    cdev_del(&telegram_cdev);
unreg_region:
    unregister_chrdev_region(dev_num, 4);
    return -1;
}

static void __exit telegram_fs_exit(void) {
    device_destroy(telegram_class, MKDEV(MAJOR(dev_num), MINOR_CTL));
    device_destroy(telegram_class, MKDEV(MAJOR(dev_num), MINOR_CHAT1));
    device_destroy(telegram_class, MKDEV(MAJOR(dev_num), MINOR_CHAT2));
    device_destroy(telegram_class, MKDEV(MAJOR(dev_num), MINOR_CHAT3));
    class_destroy(telegram_class);
    cdev_del(&telegram_cdev);
    unregister_chrdev_region(dev_num, 4);
    pr_info("telegram_fs: Unloaded successfully.\n");
}

module_init(telegram_fs_init);
module_exit(telegram_fs_exit);