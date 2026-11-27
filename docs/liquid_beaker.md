# 液体烧杯场景：GPU 粒子仿真、显存零拷贝与实时光追

本文档说明 `--scene beaker`（别名 `liquid`）的实现。场景包含一个可交互的玻璃烧杯、由 Vulkan compute shader 驱动的 PBF 液体粒子，以及直接在路径追踪中求交渲染的液体表面。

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
# 保存截图后退出
build\Release\RayTracingDemo.exe --scene beaker --frames 300 --screenshot beaker.png

# 强制 ray query compute 后端（用于和 RT pipeline 对比）
$env:RTDEMO_COMPUTE = "1"
build\Release\RayTracingDemo.exe --scene beaker
```

场景默认参数：1280×720 窗口、1 spp、5 次弹射、NEE 5 跳、RT 软阴影。

## 2. 每帧数据流

```
CPU（仅初始化/重置）
  └─ 种子粒子位置 → staging buffer → vkCmdCopyBuffer → particlesA（GPU_ONLY）

GPU 仿真（每帧）
  ├─ liquid_predict.comp      A → B：重力积分 + 迭代仿真哈希
  └─ ×5 次 PBF 迭代
       ├─ liquid_density.comp  当前缓冲 → 密度 / λ 缓冲
       └─ liquid_relax.comp    压力投影 + 粘性 + 烧杯/桌面碰撞 → 另一缓冲
  └─ liquid_render_grid.comp  最终 A → 渲染哈希（头 + 每粒子 27 个 next 槽）

GPU 光追（同一帧，紧接着）
  └─ path_tracer.rgen / path_tracer.comp
       直接读取 particlesA + renderHeads + renderNext + LiquidConstants
       → 渲染哈希 3D DDA + 解析球求交 → 水体着色
```

关键点：**仿真写入的 `particlesA` 与光追读取的粒子 SSBO 是同一个 `VkBuffer`**。光追阶段不需要任何 CPU 回读、缓冲拷贝或同步等待。

## 3. 缓冲与描述符

### 3.1 仿真资源（`LiquidSim` 私有描述符集）

| Binding | 资源 | 说明 |
| --- | --- | --- |
| 0 | `particlesA` | SOA/双缓冲 A；最终结果与光追共享 |
| 1 | `particlesB` | PBF 迭代双缓冲 B |
| 2 | `simHeads` | 仿真邻域哈希头（32768 桶） |
| 3 | `simNext` | 每粒子单条链表 next |
| 4 | `renderHeads` | 渲染哈希头（65536 桶，存节点号） |
| 5 | `renderNext` | 每粒子 27 个单元的 next 槽 |
| 6 | `LiquidConstants` | UBO（CPU 每帧写入 + `vkCmdUpdateBuffer` 迭代状态） |
| 7 | `lambda` | PBF 拉格朗日乘子 |

所有粒子/哈希缓冲使用 `VMA_MEMORY_USAGE_GPU_ONLY`。`particlesA` 只在重置时通过 staging buffer 上传一次种子状态。

### 3.2 光追描述符集（set 0 的扩展）

| Binding | 资源 |
| --- | --- |
| 19 | `particlesA`（只读 SSBO） |
| 20 | `renderHeads`（只读 SSBO） |
| 21 | `renderNext`（只读 SSBO） |
| 22 | `LiquidConstants`（UBO） |

非烧杯场景仍保留这些绑定，但 `LiquidConstants.counts.w = 0`，着色器在 `traceLiquid()` 入口直接返回，不产生遍历开销。

## 4. 物理仿真

实现位于 [LiquidSim.h](../src/sim/LiquidSim.h) / [LiquidSim.cpp](../src/sim/LiquidSim.cpp)，着色器为 `shaders/liquid_*.comp`。

### 4.1 方法

采用 Position Based Fluids（PBF）：

1. **预测**：`v += g·dt`，`p += v·dt`；写入乒乓缓冲 B 并建立仿真哈希（粒子中心所在单元）。
2. **密度**：poly6 核计算密度 `ρ` 与约束 `C = ρ/ρ0 − 1`；spiky 核计算梯度，得到 λ：
   `λ_i = −C_i / (Σ_k |∇_{p_k} C_i|² + ε)`。
3. **压力投影**：`Δp_i = (1/ρ0) Σ_j (λ_i + λ_j) ∇W_spiky(p_i − p_j)`，同时施加 XSPH 粘性与速度修正。
4. **碰撞**：把粒子变换到烧杯局部空间，约束杯底、内壁与杯口；再回到世界空间做桌面碰撞。碰撞使用**渲染半径**，避免可见球体穿透玻璃/桌面。
5. **迭代**：每个子步 5 次（密度 + 投影），每帧 2 子步；A/B 缓冲交替，5 次后结果回到 A。
6. **渲染网格**：每粒子按渲染半径插入覆盖的哈希单元。链表节点号 = `particleIndex * 27 + slot`，光追遍历时只需 `node / 27` 即可取回粒子，哈希冲突不会破坏链表。

### 4.2 主要参数

| 常量 | 值 | 说明 |
| --- | --- | --- |
| `kCapacity` | 16384 | 粒子槽位上限 |
| `kSpacing` | 0.024 m | 初始晶格间距 |
| `kParticleRadius` | 0.012 m | 仿真粒子半径 |
| `kRenderRadius` | 0.028 m | 渲染球半径（略大于间距，使并集连续） |
| `kSmoothingRadius` | 0.040 m | 邻域核半径 h |
| 液体填充 | 约 0.52 m | 约 1.26 万活跃粒子 |
| 烧杯内半径 / 杯底 / 杯口 | 0.365 / 0.035 / 1.10 m | 碰撞体积 |
| PBF 迭代 | 5 × 2 子步 | 每帧 10 次密度/投影 |

静止密度由 CPU 在同一晶格与 poly6 核下积分得到（约 69430），避免手工调参导致初始压缩/膨胀。

## 5. 光追渲染

### 5.1 求交

液体不在 TLAS 中（避免每帧重建 1 万+ 实例的加速结构）。`shaders/shared/liquid.glsl` 提供：

- AABB slab 求交，确定液体哈希范围；
- Amanatides & Woo 3D DDA 逐单元遍历；
- 每个哈希桶的节点链表中做解析射线-球求交，取最近命中；
- 与 TLAS（玻璃烧杯、桌面、道具）的最近命中比较，液体更近时进入水体着色。

RT pipeline 与 ray query compute 后端在各自的主循环中调用同一套函数，因此两种后端画面一致。

### 5.2 水体着色

- Fresnel 环境反射 + 太阳高光；
- 直接光 NEE（与场景解析光源一致）；
- 天空半球补光：因为玻璃在阴影射线中按不透明处理，杯身内部接不到直射光，用环境补光保持蓝色体积感；
- 平滑法线：用命中点周围粒子的密度梯度生成连续法线，避免每个粒子球看起来像独立小球；
- 散射后继续路径追踪，参与后续反射/折射。

### 5.3 薄壁玻璃

烧杯网格有内外两层壁。若按物理界面逐个折射，一次穿越需要 4 次弹射。场景材质把 IOR 设为负值（`-1.45`）标记薄玻璃：

- 着色器使用 `abs(ior)` 做 Fresnel/折射；
- 折射后把光线起点沿折射方向推进 0.045 m，跨过 0.035 m 壁厚；
- 视觉上保留内外壁轮廓与杯口，但一次穿越只消耗 2 次界面弹射。

## 6. 零拷贝说明

- 运行期 CPU **不读取**粒子位置、哈希或速度；RT 与仿真共享 `particlesA`。
- 仿真与渲染在同一命令缓冲中顺序记录，命令之间使用 memory barrier 保证可见性，无需 `vkDeviceWaitIdle`（重置除外）。
- 仅初始化/重置时：CPU 生成种子 → staging buffer → `vkCmdCopyBuffer` 到 `particlesA`，一次 PCIe 上传。
- PBF 迭代缓冲索引通过 4 字节 `vkCmdUpdateBuffer` 写入 `LiquidConstants.runtime.x`，不经过 CPU 回写 UBO。

## 7. 性能参考

测试平台：NVIDIA GeForce RTX 5070，Vulkan 1.4，Release 构建。

| 设置 | 结果 |
| --- | --- |
| 1280×720，1 spp，5 跳，RT pipeline | 约 34–45 FPS（含每帧 20 次 PBF dispatch） |
| 960×540，ray query compute | 约 65 FPS |
| 仅光追（UI 暂停液体） | 帧时间基本不变，说明瓶颈在光追而非仿真 |

优化提示：降低 `Render scale`、`Max bounces` 或暂停液体可显著提升帧率；液体场景默认固定 1 spp，依靠逐帧累积收敛。

## 8. 调试与验证

```powershell
# 自动倾斜演示（观察液体晃动/泼洒）
build\Release\RayTracingDemo.exe --scene beaker --animate 1 --frames 260 --screenshot tilt.png

# 对比 compute 后端
$env:RTDEMO_COMPUTE = "1"
build\Release\RayTracingDemo.exe --scene beaker --frames 120 --screenshot compute.png
```

启动日志会输出：

- `LiquidSim: lattice rest density ...`
- `LiquidSim: seeded N particles ...`
- `LiquidSim: capacity ... sim hash ... render hash ...`

## 9. 已知限制

- 有限迭代的 PBF 在深水柱下会轻微压缩；液面仍保留粒子尺度的颗粒感。
- 液体不参与 GI 探针与阴影投射；玻璃在阴影射线中按不透明处理，杯内液体主要靠环境光与杯口直射光照明。
- 未实现焦散、表面张力与体积吸收；液体主体使用风格化蓝色漫反射 + Fresnel 反射。
- 使用 Vulkan compute shader 而非 CUDA：这样 NVIDIA/AMD/Intel 与 Android ray query 后端可以共用同一份仿真；零拷贝通过共享 SSBO 实现，不需要 CUDA-Vulkan external memory 互操作。
