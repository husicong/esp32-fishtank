# ESP32-S3 赛博鱼缸（ST7789 240×320）

一块 ESP32-S3 + 一张 8 针 ST7789 彩屏，徒手画出来的 320×240 横屏霓虹赛博鱼缸：
**黑底 + 顶部白色数字时钟 + 霓虹描边的神仙鱼 / 海龟 / 小鱼群 + 荧光绿水草 + 气泡 + 微尘**，
全屏 RGB565 帧缓冲，PSRAM 预渲染背景，矢量笔画实时抗锯齿描边，约 9.5 fps。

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

- **背景**：近黑深水渐变（`#04060b`），底部一条极淡的青蓝水色带，110 颗预烘焙微尘
- **时钟**：顶部居中 `HH:MM`，自绘矢量笔画数字（0-9 全手写弧线/直线，非点阵字体），带淡蓝辉光；**开机显示 13:19**，之后按分钟自走（跨天回绕），整组数字缓存成 128×62 精灵，每分钟重绘一次
- **神仙鱼**：青色霓虹线条，叶形身体 + 飘动背鳍/腹鳍 + 燕尾，鳍尖随 `sin` 波动，左右缓慢巡游
- **海龟**：橙色霓虹描边，龟壳椭圆 + 三条壳纹 + 划水的四只短鳍 + 头眼，左右缓慢巡游
- **小鱼群**：10 条实心霓虹小鱼（红/黄/青/粉/紫/橙/绿），椭圆身体 + 摆尾 + 深色眼点，随机游动、碰边折返
- **水草**：11 根荧光绿水草（三种绿），从屏幕底部向上生长，正弦摇摆 + 小叶片；带同色柔光晕
- **气泡**：8 个描边小气泡，自下而上漂升并左右晃
- **点缀**：底部 7 条漂移的青色水光短横线 + 16 颗闪烁微尘

## 渲染实现要点

| 手段 | 说明 |
|---|---|
| 全屏帧缓冲 | `static uint16_t fb[320*240]` 放内部 RAM，逐像素混合才够快 |
| 背景预渲染 | `bg` 用 `ps_malloc` 放 PSRAM，每帧 `memcpy` 到 `fb` 再叠加动态层 |
| 细线抗锯齿 | `strokeThin` 沿主轴步进，用双线性权重摊到 4 个相邻像素（无 `sqrt`，比撒圆点快 5 倍） |
| 光晕 | `plotSoft` 二次衰减软边圆点（不做 `sqrt`），粗线按半径稀疏采样 |
| 时钟精灵 | `clkBuf[128*62]` 缓存当前 `HH:MM`，仅在分钟变化时用矢量笔画重绘 |
| 混合 | `blend565` 纯整数移位（Xtensa 没有硬件除法） |
| SPI 20MHz | 40MHz 在面包板杜邦线上会丢帧/定格，20MHz 稳 |
| 屏幕自愈 | 每秒重发 `SLPOUT/INVON/COLMOD/NORON/PTLOFF/MADCTL/DISPON`（正常时是空操作不闪屏）；每 15 秒硬复位 + 快速重初始化兜底 |
| 空转让出 | 主循环末尾 `yield()` |

实测：渲染 ~36ms（水草 17 / 神仙鱼 6.6 / 海龟 5.7）、推屏 ~70ms、约 9.5 fps，长时间运行无重启。

## 串口输出示例

```
fps=9.8 up=13s frames=117 upd=0.0 ren=35.7 push=69.6 ms
  bg=2.5 clk=0.1 weed=16.8 fish=3.1 angel=6.6 turtle=5.7 bub=0.7 misc=0.3
```

## License

MIT
