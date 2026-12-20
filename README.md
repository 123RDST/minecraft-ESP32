# 我的世界-ESP32 · BlockCraft

在微雪 **ESP32-S3-Touch-AMOLED-2.16** 开发板上运行的类 Minecraft 体素游戏固件，单文件 Arduino 工程（`BlockCraft.ino`），无需电脑即可在板子上游玩。

| 实机画面（主视角） | 背包 · 动物分类 |
| --- | --- |
| ![实机画面](docs/screenshot.png) | ![背包](docs/backpack.png) |
| **水流与岩浆**（石墙分隔，远端接触处凝固） | **3D 方块动物**（猪 / 羊 / 牛 / 鸡） |
| ![水流与岩浆](docs/fluid.png) | ![动物](docs/animals.png) |

> 以上图片均由板子帧缓冲经串口导出，非模拟效果图。

## 硬件

| 项目 | 参数 |
| --- | --- |
| 主控 | ESP32-S3，16MB Flash，8MB OPI PSRAM |
| 屏幕 | 2.16" 480×480 AMOLED（CO5300，QSPI，80MHz） |
| 触摸 | CST9220 电容触摸（I2C） |
| 音频 | ES8311 + I2S 功放（方块音效） |
| 其他 | AXP2101 电源管理、QMI8658 IMU |
| 串口 | 115200 baud（日志：fps / 坐标 / 视角 / 动物数量） |

## 功能特性

- **体素世界**：64×64 高度图地形、随机树木/仙人掌/矿脉，25 种程序化 16×16 像素贴图（含水、岩浆、TNT 动画帧）。
- **渲染**：内部 240×240 RGB565 后 2× 放大到 480×480；前向列 DDA + 大俯仰角精确 3D 射线；天空渐变 + 太阳圆盘与光晕；太阳方向光照模型，平滑纹素阴影（非方块阴影）。
- **光影**：朝太阳面、背光面分别受光，阴影偏冷色；天空、雾色随时间/方向一致。
- **水流与岩浆**：源强度 8 逐格衰减扩散，水最多 8 格、岩浆最多 4 格；**水与岩浆接触**：水碰岩浆源 → 黑曜石，碰流动岩浆 → 石头；岩浆碰水 → 石头并停止蔓延。
- **TNT**：点燃后 2 秒爆炸，半径约 3.1 炸坑并击飞玩家，闪光 + 音效，同时炸死范围内动物。
- **背包与快捷栏**：4 页分类背包（自然 / 矿物 / 建材 / 动物）+ 6 格快捷栏。
- **3D 方块动物**：猪、羊、牛、鸡（多立方体拼装、背面剔除、法线受光、雾化）；会随机散步、避水避岩浆；背包第 4 页选中即生成在面前，点地面也可放置。
- **战斗**：直接点屏幕上的动物即可攻击（无需准星对准），受击变红、后退、音效，3 下死亡；长按连续攻击。
- **触摸操作**：左下虚拟摇杆移动，右侧滑动转视角（带脏点过滤 + 快滑连续性判断），轻点放置 / 攻击，长按挖掘，右下圆钮跳跃，底部快捷栏切物品，背包按钮开合。
- **串口截屏**：固件运行时向串口发送字符 `s`，会输出 `SHOT 240 240` 标记 + 240×240 RGB565 原始帧缓冲（115200 字节）+ `SHOTEND`，电脑端放大 2× 转 PNG 即可得到屏幕实际画面（`docs/` 内图片即用此方式导出）。
- **串口演示命令**：`b` 打开动物分类背包，`n` 关闭背包，`a` 在面前生成一群动物，`w` 铺一个 7×7 石墙水池演示水流/岩浆接触反应（方便无触摸时测试与截图）。

## 目录结构

```
src/BlockCraft/BlockCraft.ino   主固件源码
src/BlockCraft/es8311.c/.h      板载 ES8311 音频编解码驱动（微雪官方例程）
src/BlockCraft/es8311_reg.h     寄存器定义
firmware/BlockCraft_app_0x10000.bin     应用区固件，写入地址 0x10000（仅更新游戏）
firmware/BlockCraft_full_16MB_0x0.bin   全片 16MB 镜像，写入地址 0x0（含引导+分区）
```

## 烧录

用 esptool（Python 或 ESP-IDF 自带）：

```bash
# 仅刷应用（保留其他分区）
python -m esptool -p COM16 -b 921600 write-flash 0x10000 firmware/BlockCraft_app_0x10000.bin

# 整片刷入（覆盖整片 16MB Flash）
python -m esptool -p COM16 -b 921600 write-flash 0x0 firmware/BlockCraft_full_16MB_0x0.bin
```

> 端口按实际修改，Windows 常见 `COM16`，Linux 为 `/dev/ttyACM0`。
> 也可以直接把 `firmware/BlockCraft_app_0x10000.bin` 作为 Arduino CLI 的 `--input-dir` 或按地址烧入。

## 从源码编译

1. Arduino IDE 安装 **esp32** 开发板包（Arduino-ESP32 3.x）与 **GFX Library for Arduino**。
2. 修改 `GFX_Library_for_Arduino/src/databus/Arduino_ESP32QSPI.h` 中：
   ```c
   #define ESP32QSPI_MAX_PIXELS_AT_ONCE 2048   // 原为 1024
   ```
3. 开发板配置：
   `Flash Size: 16MB`, `Flash Mode: QIO`, `Partition Scheme: Huge APP`, `PSRAM: OPI PSRAM`, `USB CDC On Boot: Enabled`
4. 用 Arduino IDE 打开 `src/BlockCraft/BlockCraft.ino` 编译上传，或使用 arduino-cli：

```bash
arduino-cli compile --fqbn esp32:esp32:esp32s3:FlashSize=16M,FlashMode=qio,PartitionScheme=huge_app,PSRAM=opi,CDCOnBoot=cdc src/BlockCraft
arduino-cli upload -p COM16 --fqbn esp32:esp32:esp32s3:FlashSize=16M,FlashMode=qio,PartitionScheme=huge_app,PSRAM=opi,CDCOnBoot=cdc src/BlockCraft
```

## 性能参考

- 平视约 15–21 fps，大俯仰角精确射线区约 9–15 fps（world 渲染 40–60ms）。

## 说明

- 本项目为个人学习/娱乐用的原创简化实现，非 Mojang 官方产品，与 Minecraft 无关联。
- `es8311.c/.h/es8311_reg.h` 来自微雪 ESP32-S3-Touch-AMOLED-2.16 官方例程，版权归其原作者所有。