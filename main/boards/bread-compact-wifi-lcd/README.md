# 编译配置命令

**配置编译目标为 ESP32S3：**

```bash
idf.py set-target esp32s3
```

**打开 menuconfig：**

```bash
idf.py menuconfig
```

**选择板子：**

```
Xiaozhi Assistant -> Board Type -> M5Stack CoreS3
```

**修改 psram 配置：**

```
Component config -> ESP PSRAM -> SPI RAM config -> Mode (QUAD/OCT) -> OCT Mode PSRAM
```

**编译：**

```bash
idf.py build
```




1. 设置编译目标为 esp32p4

```shell
idf.py set-target esp32p4 
```




Xiaozhi Assistant -> Board Type -> waveshare—nano

**修改 psram 配置：**

```
Component config -> ESP PSRAM -> SPI RAM config -> Mode (QUAD/OCT) -> QUAD Mode PSRAM
```

**修改 Flash 配置：**

```
Serial flasher config -> Flash size -> 16 MB
Partition Table -> Custom partition CSV file -> partitions/v1/16m.csv
```

idf.py -p COM1140 -b 1152000 flash


**编译：**

```bash
idf.py build
```

**合并BIN：**

```bash
idf.py merge-bin -o xiaozhi-nano.bin -f raw
```

idf.py -p COM1140 -b 1152000 flash


![alt text](FsOoJPJC10BiOchqCIN1ZnU4DTEi.jpg)


![alt text](image.png)