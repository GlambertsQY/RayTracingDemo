# 液体烧杯场景：GPU 粒子仿真、显存零拷贝与实时光追

本文档说明 `--scene beaker`（别名 `liquid`）的实现。场景包含一个可交互的玻璃烧杯、由 Vulkan compute shader 驱动的 PBF 液体粒子，以及用解析水平面在路径追踪中实时渲染的清水水面。

![液体烧杯](images/beaker.png)

## 1. 快速开始

```powershell
cmake --preset vs2026
cmake --build --preset release
build\Release\RayTracingDemo.exe --scene beaker
```

| 操作 | 功能 |
| --- | --- |
| 左键拖拽 | 倾斜 / 旋转烧杯（可把液体倒到桌面上） |
| 右键拖拽 | 环绕相机 |
| 滚轮 | 缩放 |
| `F1` | 显示/隐藏 UI |
| UI「Auto tilt」 | 自动左右倾倒演示 |
| UI「Pause liquid」 | 暂停仿真（便于观察累积收敛或截图） |
| UI「Reset beaker + liquid」 | 烧杯回正并重新播种液体 |

命令行调试选项：

```powershell
# 保存截图后退出（截图模式固定 1/60 步长并忽略鼠标输入，保证液面状态可复现）
build\Release\RayTracingDemo.exe --scene beaker --frames 600 --screenshot beaker.png

# 强制 ray query compute 后端（用于和 RT pipeline 对比）
$env:RTDEMO_COMPUTE = "1"
build\Release\RayTracingDemo.exe --scene beaker
```

场景默认参数：1280×720 窗口、1 spp、5 次弹射、NEE 5 跳、RT 软阴影。

## 2. 每帧数据流

```
CPU（仅初始化/重置）
  └─ 种子粒子位置 → staging buffer → vkCmdCopyBuffer → particlesA（GPU_ONLY）

GPU 仿真（每帧 2 子步）
  ├─ liquid_predict.comp      重力积分 + 建立邻居哈希（A → B）
  ├─ ×7 PBF 迭代
  │    ├─ liquid_density.comp   密度 / λ（当前缓冲 → λ 缓冲）
  │    └─ liquid_relax.comp     压力投影 + XSPH 粘性 + 烧杯/桌面碰撞（B ↔ A 交替）
  ├─ liquid_heightfield.comp  杯内粒子 y 的原子最大值 → 1×1 R32_UINT
  └─ liquid_surface.comp      取回高度位模式 → clamp 到杯口上限 → 1×1 R32_SFLOAT

GPU 光追（同一帧，紧接着）
  └─ path_tracer.rgen / path_tracer.comp
       textureLod(gWaterHeight) → 液面高度 → 解析水平面求交
       → Fresnel 天空/柔光箱反射 + 折射 + 按路径长度的水体吸收
```

关键点：**仿真写入的 `particlesA`、1×1 液面高度纹理，与光追读取的是同一份显存**。光追阶段不需要任何 CPU 回读、缓冲拷贝或同步等待。

## 3. 缓冲与描述符

### 3.1 仿真资源（`LiquidSim` 私有描述符集）

| Binding | 资源 | 说明 |
| --- | --- | --- |
| 0 | `particlesA` | 双缓冲 A；最终结果与光追共享 |
| 1 | `particlesB` | PBF 迭代双缓冲 B |
| 2 | `simHeads` | 仿真邻域哈希头（32768 桶） |
| 3 | `simNext` | 每粒子单条链表 next |
| 4 | `heightBits` | 1×1 R32_UINT storage image，原子最大值累积液面高度 |
| 5 | `heightfield` | 1×1 R32_SFLOAT storage image，供光追采样 |
| 6 | `LiquidConstants` | UBO（CPU 每帧写入 + `vkCmdUpdateBuffer` 迭代状态） |
| 7 | `lambda` | PBF 拉格朗日乘子 |

所有粒子/哈希缓冲与液面纹理使用 `VMA_MEMORY_USAGE_GPU_ONLY`。`particlesA` 只在重置时通过 staging buffer 上传一次种子状态。

### 3.2 光追描述符集（set 0 的扩展）

| Binding | 资源 |
| --- | --- |
| 19 | 1×1 液面高度纹理（`sampler2D`，RGBA 之外只有 R 通道） |
| 22 | `LiquidConstants`（UBO） |

非烧杯场景仍保留这些绑定，但 `LiquidConstants.counts.w = 0`，`waterLevel()` 直接返回 0，水面求交立即返回 miss，不产生额外开销。

## 4. 物理仿真

实现位于 [LiquidSim.h](../src/sim/LiquidSim.h) / [LiquidSim.cpp](../src/sim/LiquidSim.cpp)，着色器为 `shaders/liquid_*.comp`。

### 4.1 方法

采用 Position Based Fluids（PBF）：

1. **预测**：`v += g·dt`，`p += v·dt`；写入乒乓缓冲 B 并建立仿真哈希（粒子中心所在单元）。
2. **密度**：poly6 核计算密度 `ρ` 与约束 `C = ρ/ρ0 − 1`；spiky 核计算梯度，得到 λ：
   `λ_i = −C_i / (Σ_k |∇_{p_k} C_i|² + ε)`。
   约束取 `max(C, 0)` 单向形式：自由表面粒子不产生负压，避免被吸成一团后弹飞。
3. **压力投影**：`Δp_i = (1/ρ0) Σ_j (λ_i + λ_j) ∇W_spiky(p_i − p_j)`，同时施加 XSPH 粘性与速度修正；单次修正限幅 `0.10·h`。
4. **碰撞**：把粒子变换到烧杯局部空间，约束杯底、内壁与杯口；再回到世界空间做桌面碰撞。碰撞使用粒子半径，避免可见水体穿透玻璃/桌面。
5. **迭代**：每个子步 7 次（密度 + 投影），每帧 2 子步。A/B 缓冲交替，**7 为奇数**，迭代结束后结果回到 A，下一子步的预测直接从 A 读取。

### 4.2 液面高度归一

粒子本身不再参与求交。`liquid_heightfield.comp` 只对**杯内**粒子（局部半径 ≤ 杯内半径、高度 ≤ 杯口）做 `imageAtomicMax`，把 `floatBitsToUint(p.y)` 写入 1×1 R32_UINT——正浮点数的位模式单调，可以直接按无符号整数比大小。随后 `liquid_surface.comp` 用单线程读回该位模式、`uintBitsToFloat` 还原高度、clamp 到杯口下方，写入 1×1 R32_SFLOAT。

这样水面高度在 GPU 上完成归约，CPU 完全不参与，光追只需一次 `textureLod` 采样。

### 4.3 主要参数

| 常量 | 值 | 说明 |
| --- | --- | --- |
| `kCapacity` | 16384 | 粒子槽位上限 |
| `kSpacing` | 0.024 m | 初始晶格间距 |
| `kParticleRadius` | 0.012 m | 粒子半径 |
| `kSmoothingRadius` | 0.040 m | 邻域核半径 h |
| 液体填充 | 0.52 m | 14652 活跃粒子（89.4% 容量） |
| 烧杯内半径 / 杯底 / 杯口 | 0.365 / 0.012 / 1.10 m | 碰撞体积 |
| PBF 迭代 | 7 × 2 子步 | 每帧 30 次 compute dispatch |
| `kHeightfieldResolution` | 1 | 液面高度归约到 1×1 纹理 |

静止密度由 CPU 在同一晶格与 poly6 核下积分得到（约 69430），避免手工调参导致初始压缩/膨胀。

## 5. 光追渲染

### 5.1 求交

`shaders/shared/liquid.glsl` 提供：

- `waterLevel()`：采样 1×1 高度纹理，减去 `kWaterSurfaceOffset`（贴合粒子半径的水面偏移）；
- `traceWater()`：解析水平面求交——只在“空气 → 水”方向生效，命中点必须落在杯内水柱范围内，然后与 TLAS 的最近命中比较取近者；
- 法线 = 竖直方向 + 毫米级静态涟漪，用于让反射/折射略微起伏，但不产生步进噪声。

因为求交是解析的，水面不会出现高度场步进常见的伪交点、黑斑或噪点。

### 5.2 水面着色

- **反射**：Fresnel 反射天空 + 解析面光源（柔光箱/窗形灯）的镜面反射 NEE；两者分开控制强度，避免 6.0 亮度的灯板直接过曝；
- **折射**：`eta = 1 / IOR`，折射光线继续路径追踪，真实采样杯内物体——这是“透过水看到水下物体被放大/错位”的来源；
- **吸收**：光线在水内每前进一段距离，按 `(1 − waterColor) · absorption` 衰减 RGB，清水因此随深度带一点青蓝；
- **水线约束**：贴近杯壁的薄水层略增青蓝，让水线更容易读出来。

### 5.3 玻璃烧杯

- 外径 0.375 / 内径 0.365 / 壁厚 1 cm / 底厚 0.012 / 高 1.10，96 段圆柱；
- IOR 1.45，按真实双壁玻璃逐界面折射（进入 + 离开两次界面）；
- **介质感知**：水面以下的杯壁外侧是水，`relativeIor = glassIor / 1.33`；水面以上是空气，`relativeIor = glassIor`。否则水→玻璃界面会错误地全内反射，把水体和杯底压黑；
- 玻璃 **不投射阴影**（`castsShadow = false`），否则整只烧杯会把桌面与水体压黑，清水无法透光；
- 烧杯整体抬高 6 mm，避免杯底外表面与桌面共面时折射起点被推进桌面内部。

## 6. 零拷贝说明

- 运行期 CPU **不读取**粒子位置、哈希或液面高度；光追与仿真共享同一块粒子显存与同一张 1×1 高度纹理。
- 仿真与渲染在同一命令缓冲中顺序记录，命令之间使用 memory barrier 保证可见性，无需 `vkDeviceWaitIdle`（重置与描述符重建除外）。
- 仅初始化/重置时：CPU 生成种子 → staging buffer → `vkCmdCopyBuffer` 到 `particlesA`，一次 PCIe 上传。
- PBF 迭代缓冲索引通过 4 字节 `vkCmdUpdateBuffer` 写入 `LiquidConstants.runtime.x`，不经过 CPU 回写 UBO。

## 7. 性能参考

测试平台：NVIDIA GeForce RTX 5070，Vulkan 1.4，Release 构建，1280×720。

| 设置 | 结果 |
| --- | --- |
| RT pipeline，1 spp，5 跳 | 约 5–9 ms/帧（120–200 FPS），含 30 次 PBF + 2 次水面归约 dispatch |
| ray query compute 后端 | 与 RT pipeline 基本一致（约 4–8 ms/帧） |
| 暂停液体后 | 帧时间进一步下降，瓶颈在光追而非仿真 |

优化提示：降低 `Render scale`、`Max bounces` 或暂停液体可显著提升帧率；液体场景默认固定 1 spp，依靠逐帧累积收敛。

## 8. 调试与验证

```powershell
# 自动倾斜演示（观察液体晃动/泼洒）
build\Release\RayTracingDemo.exe --scene beaker --animate 1 --frames 260 --screenshot tilt.png

# 对比 compute 后端
$env:RTDEMO_COMPUTE = "1"
build\Release\RayTracingDemo.exe --scene beaker --frames 120 --screenshot compute.png
```

截图模式（`--screenshot`）会固定仿真步长为 1/60 s、忽略鼠标交互，并在液体稳定 300 帧后自动暂停仿真，让逐帧累积收敛出干净的水面。

启动日志会输出：

- `LiquidSim: lattice rest density ...`
- `LiquidSim: seeded N particles ...`
- `LiquidSim: capacity ... sim hash ... heightfield 1x1`

## 9. 已知限制

- 水面是**水平面**（叠加毫米级静态涟漪法线），没有逐像素波浪网格、焦散与泡沫；倾斜/晃动时液面仍保持水平。
- 有限迭代的 PBF 在深水柱下会轻微压缩，液面高度由粒子最高点决定。
- 液体不参与 GI 探针与阴影投射；玻璃在阴影射线中按不透明处理，杯内主要靠环境光与杯口直射光照明。
- 玻璃按双壁逐界面折射，一次穿越消耗 4 次界面弹射，因此默认 5 跳在极低掠射角下可能提前终止（表现为少量暗斑）。
- 使用 Vulkan compute shader 而非 CUDA：NVIDIA/AMD/Intel 与 Android ray query 后端共用同一份仿真；零拷贝通过共享显存实现，不需要 CUDA-Vulkan external memory 互操作。
