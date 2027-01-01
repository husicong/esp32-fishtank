# ESP32-S3 赛博鱼缸（ST7789 240×320）

一块 ESP32-S3 + 一张 8 针 ST7789 彩屏，徒手画出来的 320×240 横屏动态鱼缸：
**海龟 + 3 只水母 + 1 条小丑鱼 + 34 根水草 + 气泡 + 光柱 + 浮游生物 + 玻璃反光**，
全屏 RGB565 帧缓冲，PSRAM 预渲染背景，约 9 fps。

![接线示意](docs/wiring.svg)

## 硬件

| 器件 | 型号 / 说明 |
|---|---|
| 主控 | ESP32-S3 开发板 N16R8（16MB Flash + 8MB OPI PSRAM，CH343 串口桥） |
| 屏幕 | ST7789 240×320 SPI 8 针模块（VCC/GND/SCL/SDA/RES/DC/CS/BLK） |
| 其他 | 面包板 + 杜邦线 |

## 接线

| 屏幕引脚 | ESP32-S3 | 说明 |
|---|---|---|
| VCC | 3V3 | **只能接 3.3V，别接 5V** |
| GND | GND | 共地 |
| SCL | GPIO12 | SPI SCK |
| SDA | GPIO11 | SPI MOSI |
| RES | GPIO21 | 复位 |
| DC | GPIO14 | 数据 / 命令 |
| CS | GPIO10 | 片选 |
| BLK | 3V3 | 背光常亮 |

> 面包板注意：断电接线；`SCL/SDA` 线尽量短（≤8cm），旁边并一根 GND 抗干扰，否则高速 SPI 容易丢帧、画面定格。

## 烧录

Arduino IDE 打开 `esp32_fishtank.ino`，开发板选 ESP32S3 Dev Module：

```
Flash Size:       16MB
PSRAM:            OPI PSRAM
Flash Mode:       QIO
Partition Scheme: Default
USB-CDC On Boot:  Default
```

依赖库：`Adafruit GFX Library`、`Adafruit ST7735 and ST7789 Library`、`Adafruit NeoPixel`。

用 arduino-cli 一行烧：

```bash
FQBN="esp32:esp32:esp32s3:CDCOnBoot=default,PSRAM=opi,FlashSize=16M,FlashMode=qio,PartitionScheme=default"
arduino-cli compile --fqbn "$FQBN" .
arduino-cli upload  --fqbn "$FQBN" -p COM4 .
```

串口 115200 每 3 秒打印一次帧率与各阶段耗时（`up=运行秒数 frames=总帧数`）。

## 画面内容

- **水体背景**：渐变水体、光池、岩丘、沙地、珊瑚、远景水草，上电预渲染一次放 PSRAM
- **动态层**：水面波光、光柱、沙地焦散、浮游生物、中景水草、气泡、海龟、水母、小丑鱼、前景水草、玻璃反光
- **海龟**：龟壳斜纹 + 腹甲 + 头眼 + 四鳍划水，左右往返
- **水母**：3 只（粉紫 / 青蓝 / 淡紫），伞盖脉冲收缩上窜、舒张下沉，5 触须 + 2 口腕 + 发光点
- **小丑鱼**：橙色身体 + 3 条白带黑边 + 鳍尖黑边，胸鳍划水、尾巴扇形摆动，8 字巡游
- **水草**：中景 12 根 + 前景 18 根，随水流摆动

## 渲染实现要点

| 手段 | 说明 |
|---|---|
| 全屏帧缓冲 | `static uint16_t fb[320*240]` 放内部 RAM，逐像素混合才够快 |
| 背景预渲染 | `bg` 用 `ps_malloc` 放 PSRAM，每帧 `memcpy` 到 `fb` 再叠加动态层 |
| 移位混合 | 用移位替代逐像素 `sinf/atan2f`/除法（Xtensa 没有硬件除法） |
| SPI 20MHz | 40MHz 在面包板杜邦线上会丢帧/定格，20MHz 稳 |
| 屏幕自愈 | 每秒重发 `SLPOUT/INVON/COLMOD/NORON/PTLOFF/MADCTL/DISPON`（正常时是空操作不闪屏）；每 15 秒硬复位 + 快速重初始化兜底 |
| 空转让出 | 主循环末尾 `yield()` |

实测：渲染 ~38ms、推屏 ~70ms、约 9.2 fps，长时间运行无重启。

## 串口输出示例

```
fps=9.4 up=13s frames=116 upd=0.1 ren=37.1 push=69.7 ms
  bg=2.5 surf=2.3 ray=5.0 cau=2.0 midp=3.7 bub=1.1 fish=10.3 frp=7.8 gls=2.9
```

## License

MIT
