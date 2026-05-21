# SimpleFS

Модуль ядра Linux (версия 6.12.x), реализующий учебную файловую систему на базе блочного устройства.

#### Параметры модуля
При загрузке модуля можно указать следующие параметры:
- `disk_name`: Путь к блочному устройству
- `sb_first_sector`: Смещение первого суперблока в секторах (по умолчанию: 1).
- `sb_second_sector`: Смещение второго суперблока в секторах (по умолчанию: 256).
- `max_filename_len`: Максимальная длина имени файла (по умолчанию: 32).
- `max_file_sectors`: Размер файла в секторах (по умолчанию: 4).

#### Подготовка образа
```bash
dd if=/dev/zero of=simplefs.img bs=1M count=2
LOOP=$(sudo losetup --find --show simplefs.img)
echo "Loop device: $LOOP"
```

#### Загрузка модуля
```bash
sudo insmod simplefs.ko \
    disk_name=$LOOP \
    sb_first_sector=1 \
    sb_second_sector=256 \
    max_filename_len=32 \
    max_file_sectors=4
```

#### Монтирование
```bash
sudo mkdir -p /mnt/simplefs
sudo mount -t simplefs $LOOP /mnt/simplefs
```

#### Проверка регистрации
```bash
cat /proc/filesystems | grep simplefs
mount | grep simplefs
find /mnt/simplefs -maxdepth 1 -type f | wc -l
```

#### Тест чтения/записи
```bash
./test_simplefs /mnt/simplefs
```

#### Тест IOCTL
```bash
./test_simplefs /mnt/simplefs hashes
./test_simplefs /mnt/simplefs mapping f1
./test_simplefs /mnt/simplefs write
./test_simplefs /mnt/simplefs zero
./test_simplefs /mnt/simplefs read
./test_simplefs /mnt/simplefs erase
```

#### Очистка
```bash
sudo umount /mnt/simplefs
sudo rmmod simplefs
sudo losetup -d $LOOP
rm -f simplefs.img
```