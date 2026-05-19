# sysmon — procfs system monitor

Учебный модуль ядра Linux для курса "Ядро Linux"

Создаёт виртуальный файл `/proc/sysmon`, при каждом чтении которого
ядро собирает свежие данные о системе и отдаёт их в текстовом виде:
информацию о ядре, uptime, состоянии памяти и список процессов.

Сам модуль работает по принципу того что данные актуализируются ровно в тот момент, когда кто-то делает
read() на файл. Чтобы получить картинку, обновляющуюся раз в секунду,
используется стандартная утилита user space:

```bash
watch -n 1 cat /proc/sysmon
```

## Сборка

Требуются заголовки ядра текущей системы и базовые сборочные пакеты:

```bash
sudo apt install build-essential linux-headers-$(uname -r)
```

В каталоге проекта:

```bash
make
```

Будет собран файл `sysmon.ko` — это и есть модуль ядра.

## Запуск

```bash
sudo insmod sysmon.ko
cat /proc/sysmon
watch -n 1 cat /proc/sysmon
sudo rmmod sysmon
```

Сообщения о загрузке и выгрузке модуля попадают в журнал ядра:

```bash
dmesg | tail -n 5
```

## Пример вывода

```
==================================================
      sysmon -- system monitor (read for fresh data)
==================================================

[ SYSTEM ]
  Hostname     : ubuntu
  Kernel       : Linux 5.15.0-168-generic
  Architecture : aarch64
  Uptime       : 1234 seconds
  CPUs online  : 6 of 6

[ MEMORY ]
  Total RAM  :     7891 MiB
  Free  RAM  :     5234 MiB
  Used  RAM  :     2657 MiB
  Buffers    :      120 MiB
  Total swap :     2048 MiB
  Free  swap :     2048 MiB

[ PROCESSES ]  (top 15 by PID)
  PID    PPID   COMMAND
  1      0      systemd
  2      0      kthreadd
  ...
  Total processes: 287

==================================================
```

## Проверка


```bash
watch -n 1 'cat /proc/sysmon | grep -E "Total processes|Free  RAM"'
```


```bash
for i in $(seq 50); do sleep 60 & done

python3 -c "x = bytearray(500*1024*1024); import time; time.sleep(30)"
```
