# Лабораторная работа №8 — MiniFS

In-memory файловая система для Linux, интегрированная с VFS.

## Сборка и запуск

```bash
cd minifs
make
sudo insmod ./minifs.ko
sudo mkdir -p /mnt/minifs
sudo mount -t minifs none /mnt/minifs

echo hello | sudo tee /mnt/minifs/file.txt
sudo cat /mnt/minifs/file.txt
sudo ls -l /mnt/minifs
sudo mkdir /mnt/minifs/dir

cat /proc/minifs_stats

sudo umount /mnt/minifs
sudo rmmod minifs
```

Удобные цели Makefile:

```bash
make load
make unload
make reload
```

## Запуск тестов

```bash
cd minifs && make load
../tests/test_minifs.sh /mnt/minifs
make unload
```

Тесты проверяют: чтение/запись, несколько файлов, `ls`, `mkdir`, вложенные
директории, `unlink`, `rmdir`, `rename`, `/proc/minifs_stats`, лимит размера.

## Параметры модуля

| Параметр    | Тип   | По умолчанию | Описание                                         |
|-------------|-------|--------------|--------------------------------------------------|
| `max_bytes` | ulong | `16777216`   | Максимальный суммарный размер данных в ФС (байт) |


