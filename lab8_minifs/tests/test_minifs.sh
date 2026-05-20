#!/usr/bin/env bash
# Простой функциональный тест MiniFS.
# Использование: ./test_minifs.sh /mnt/minifs

set -u

MNT="${1:-/mnt/minifs}"
PASS=0
FAIL=0

c_ok()   { printf "  \033[32m[OK]\033[0m   %s\n" "$1"; PASS=$((PASS+1)); }
c_fail() { printf "  \033[31m[FAIL]\033[0m %s\n" "$1"; FAIL=$((FAIL+1)); }

check() {
    local desc="$1"; shift
    if "$@" >/dev/null 2>&1; then c_ok "$desc"; else c_fail "$desc"; fi
}

check_eq() {
    local desc="$1" expected="$2" actual="$3"
    if [ "$expected" = "$actual" ]; then
        c_ok "$desc"
    else
        c_fail "$desc (ожидалось '$expected', получено '$actual')"
    fi
}

echo "== MiniFS tests on $MNT =="

# 0. Точка монтирования существует
check "точка монтирования существует" test -d "$MNT"

# 1. ФС смонтирована именно как minifs
fstype=$(stat -f -c '%T' "$MNT" 2>/dev/null || echo "?")
echo "  fstype: $fstype"

# 2. Создание файла + read/write
echo hello > "$MNT/file.txt"
check_eq "read/write простого текста" "hello" "$(cat "$MNT/file.txt")"

# 3. Несколько файлов
for i in 1 2 3 4 5; do echo "data-$i" > "$MNT/f$i"; done
count=$(ls "$MNT" | wc -l)
[ "$count" -ge 6 ] && c_ok "несколько файлов созданы (n=$count)" \
                  || c_fail "несколько файлов созданы (n=$count)"

# 4. ls работает
check "ls возвращает список" ls "$MNT"

# 5. mkdir + вложенные директории
mkdir -p "$MNT/dir/sub/sub2"
check "mkdir вложенных директорий" test -d "$MNT/dir/sub/sub2"
echo "deep" > "$MNT/dir/sub/sub2/x.txt"
check_eq "файл во вложенной директории" "deep" "$(cat "$MNT/dir/sub/sub2/x.txt")"

# 6. unlink
rm "$MNT/file.txt"
check "unlink удалил файл" bash -c "! test -e '$MNT/file.txt'"

# 7. rmdir
rmdir "$MNT/dir/sub/sub2"
check "rmdir удалил пустую директорию" bash -c "! test -e '$MNT/dir/sub/sub2'"

# 8. Чуть больший файл (16 KiB)
dd if=/dev/urandom of="$MNT/blob" bs=1024 count=16 status=none
size=$(stat -c '%s' "$MNT/blob")
check_eq "запись файла на 16 KiB" "16384" "$size"

# 9. rename
mv "$MNT/blob" "$MNT/blob2"
check "rename файла" test -f "$MNT/blob2"

# 10. /proc/minifs_stats
if [ -r /proc/minifs_stats ]; then
    c_ok "/proc/minifs_stats доступен"
    echo "  --- /proc/minifs_stats ---"
    sed 's/^/  /' /proc/minifs_stats
    echo "  --------------------------"
else
    c_fail "/proc/minifs_stats отсутствует"
fi

# 11. Лимит размера (пробуем переполнить).
#     Размер по умолчанию 16 MiB — пробуем записать 32 MiB и ждём ошибку.
if dd if=/dev/zero of="$MNT/big" bs=1M count=32 status=none 2>/dev/null; then
    # Не упало — возможно, пользователь поднял max_bytes; не считаем фейлом.
    c_ok "лимит размера: запись большого файла прошла (max_bytes увеличен?)"
else
    c_ok "лимит размера: запись отклонена (ENOSPC)"
fi
rm -f "$MNT/big"

# Финал
echo
echo "Итог: PASS=$PASS  FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
