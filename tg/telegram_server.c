#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdint.h>
#include <errno.h>

#define REQ_READ  1
#define REQ_WRITE 2
#define MAX_DATA_SIZE 512

#define MAX_CHATS 3
#define MAX_MESSAGES 10
#define MSG_LEN 256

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

// Простая структура для хранения сообщений в памяти
struct chat_storage {
    char messages[MAX_MESSAGES][MSG_LEN];
    int count;
};

struct chat_storage database[MAX_CHATS];

// Предустановка начальной истории для прохождения тестов
void init_database(void) {
    // Чат 1
    strcpy(database[0].messages[0], "[Мария] Привет\n");
    strcpy(database[0].messages[1], "[Владимир] Добрый день\n");
    strcpy(database[0].messages[2], "[Мария] Как дела?\n");
    database[0].count = 3;

    // Чат 2
    strcpy(database[1].messages[0], "[Преподаватель] Где курсовая?\n");
    database[1].count = 1;

    // Чат 3
    strcpy(database[2].messages[0], "[Бот] Добро пожаловать в мессенджер!\n");
    database[2].count = 1;
}

int main(void) {
    int fd = open("/dev/telegram_ctl", O_RDWR);
    if (fd < 0) {
        perror("Ошибка открытия /dev/telegram_ctl. Загружен ли модуль?");
        return 1;
    }

    init_database();
    printf("[Server] Эмулятор мессенджера запущен. Ожидание запросов от ядра...\n");

    struct telegram_req req;
    struct telegram_resp resp;

    while (1) {
        ssize_t bytes = read(fd, &req, sizeof(struct telegram_req));
        if (bytes < 0) {
            if (errno == EINTR) continue;
            perror("Ошибка чтения управляющего канала");
            break;
        }

        // Заполнение базового ответа
        resp.req_id = req.req_id;
        resp.status = 0;
        resp.data_len = 0;
        memset(resp.data, 0, MAX_DATA_SIZE);

        int chat_idx = req.chat_id - 1; // minor 1,2,3 -> index 0,1,2

        if (chat_idx < 0 || chat_idx >= MAX_CHATS) {
            resp.status = -ENODEV; // Обработка ошибки: несуществующий чат
        }
        else if (req.type == REQ_READ) {
            // Чтение сообщений: собираем строки вместе
            char buffer[MAX_DATA_SIZE] = {0};
            for (int i = 0; i < database[chat_idx].count; i++) {
                strncat(buffer, database[chat_idx].messages[i], sizeof(buffer) - strlen(buffer) - 1);
            }
            resp.data_len = strlen(buffer);
            memcpy(resp.data, buffer, resp.data_len);
            printf("[Server] Чтение чата %d (передано %d байт)\n", req.chat_id, resp.data_len);
        }
        else if (req.type == REQ_WRITE) {
            // Удаление символа перевода строки в конце (если есть от команды echo)
            if (req.data_len > 0 && req.data[req.data_len - 1] == '\n') {
                req.data[req.data_len - 1] = '\0';
            }

            if (database[chat_idx].count < MAX_MESSAGES) {
                snprintf(database[chat_idx].messages[database[chat_idx].count], MSG_LEN, "[Пользователь] %s\n", req.data);
                database[chat_idx].count++;
            } else {
                for (int i = 1; i < MAX_MESSAGES; i++) {
                    strcpy(database[chat_idx].messages[i - 1], database[chat_idx].messages[i]);
                }
                snprintf(database[chat_idx].messages[MAX_MESSAGES - 1], MSG_LEN, "[Пользователь] %s\n", req.data);
            }
            printf("[Server] Запись в чат %d: %s\n", req.chat_id, req.data);
        }

        write(fd, &resp, sizeof(struct telegram_resp));
    }

    close(fd);
    return 0;
}