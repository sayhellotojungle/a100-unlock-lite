> 事实来源：源码 + 两轮真机实测（2026-12-03：转成 A100 80GB PCIe 的 CMP 170HX，
> Debian 13 / 6.12.118 / 驱动 615.71.09；2026-12-05：CMP 原生身份 + 64 GiB 几何 +
> `--pcie-gen 4`）。实测记录见
> [VALIDATION.md](VALIDATION.md#实测记录2026-12-03)；本文件里标"未验证"的项才是未测的。

# FEATURES — 五项功能的寄存器契约

每节一张表（地址 / 值 / 掩码 / 阶段 / 前置 / 校验方式）加一段"为什么这样写"。
地址均为 BAR0 偏移，取自 `kernel/a100_unlock/registers.h` 与 `runtime/internal.h`。
表中 `阶段` 指该写落在 Booter 事务的哪一段；`掩码` 是 read-modify-write 的 `write & mask`
语义，`mask` 列同时给出写入位与被清除位。批次与槽位规则见
[§6 批次机制](#6-批次机制gu_recipe_prepare)，事务阶段见
[ARCHITECTURE.md](ARCHITECTURE.md)。

| 功能 | 开关 | 条数 | 位置 |
|------|------|------|------|
| FP64 / 满速 SM clock | `fma`（仅内核命令行，sysfs 只读） | 2 | `ampere_selectors[]` |
| PCIe P2P | `p2p`（仅内核命令行，sysfs 只读） | 8 | `p2p_privileged[]` |
| SM-RECONFIG（TPC 使能覆盖） | `sm_reconfig`（仅内核命令行，sysfs 只读） | 8 | `ga100_privileged[]`（表内一组） |
| HBM/L2 ECC | `ecc`（仅内核命令行，sysfs 只读） | 11 | `ga100_ecc_enable[]` |
| Privileged PLM + 交接 | 无条件 | 45 + 13 | `ga100_privileged[]` / `ga100_handover[]` |
| 运行期内存时钟 | `a100_mclk_ndiv` 等（sysfs 可写） | — | host 侧直写，见 §5 |

"仅内核命令行，sysfs 只读"= `module_param(..., 0444)`：这四个只在模块 init 时读一次，
运行期 `echo` 进 `/sys/module/a100_unlock/parameters/` 会得到 `Permission denied`
（改动前是 `0644`，能写进一个不会有人再读的值）。运行期那三个旋钮仍是 `0644`。

**这些参数怎么下发到内核命令行，不由本模块负责**：文件、键名、`apply` 的备份与回读，
全部见 [CONFIG.md](CONFIG.md)；本文只讲每个开关写了哪些寄存器。

---

## 1. FP64 与满速 SM clock（`fma=1`）

| 地址 | 值 | 掩码 | 阶段 | 前置 | 校验方式 |
|------|-----|------|------|------|----------|
| `0x82381c` `FEATURE_OVERRIDE_SM_SPEED`（低） | `0x88888888` | 全写 | SEC2 payload，L3 | privileged 表已开 | 事务后 host 读回比对 |
| `0x823820` `FEATURE_OVERRIDE_SM_SPEED`（高） | `0x8` | 全写 | SEC2 payload，L3 | 同上 | 同上 |

表：`ampere_selectors[]`，由 `gu_family.selectors` 挂入，`GU_SS0_UNLOCK` / `GU_SS1_UNLOCK` 两个常量。

**为什么这样写**：这两条是 Ampere 的 feature-override selector，直接改写 SM speed 的
feature override，让 FP64 不再按算力 bin 降级、SM clock 走满速率 profile。它们由 SEC2 payload
在 **level 3** 写入，而 SEC2 本身就运行在最高特权级，因此**不需要、本模块也确实不打开
`FEAT_PLM`（`0x823804`）**——见 §7。selector 排在扁平序列最前，保证后续块在同一 launch 里
看到已生效的速率域。

## 2. PCIe P2P（`p2p=1`）

顺序**固定**，`0x122678`（trap action）必须最后写，因为写它才真正武装 trap 30：

| # | 地址 | 值 | 掩码 | 阶段 | 前置 | 校验方式 |
|---|------|-----|------|------|------|----------|
| 1 | `0x13affc` P2P PLM | `0xffffffff` | 全写 | SEC2 payload | privileged 已开 | 回读（全 1 PLM 对 host 可读为"缺失"属正常） |
| 2 | `0x122778` trap PLM | `0xfffffb9f` | 全写 | 同上 | — | 回读 |
| 3 | `0x122478` trap match | `0x821030` | 全写 | 同上 | 先装 match | 回读 |
| 4 | `0x1224f8` trap mask | `0xfc000000` | 全写 | 同上 | 先装 match | 回读 |
| 5 | `0x122578` trap data1 | `0` | 全写 | 同上 | — | 回读 |
| 6 | `0x1225f8` trap data2 | `0` | 全写 | 同上 | — | 回读 |
| 7 | `0x1226f8` trap cfg | `0x3c060` | 全写 | 同上 | — | 回读 |
| 8 | `0x122678` trap action | `0x11` | 全写 | 同上 | **必须最后** | 回读 |
| 校验 | `0x821030` secure option | 期望 `0` | — | host 侧 | 8 条全部落地 | host 回读必须为 `0` |

**为什么这样写**：这是一套 Ampere 通用 workaround——用 trap 30 把对 `0x821030`
（P2P secure option）的**读**拦截掉，返回 data1/data2 的 `0`，从而在不动 PLM 权限之外的东西
的前提下放行 P2P 邮箱。install-match/data 早于 action 是硬件要求：action 一写就生效，
match/mask 还没配好会拦错地址。

host 侧回读 `0x821030` 是**唯一的成功判据**，日志为
`a100_unlock: PCIe P2P mailbox permissions and read override enabled`。回读非 0 时模块立刻写
`0x122678 = 0` **拆掉 trap**（不留半开状态），整笔事务判 `-EIO` 失败 → 走 FLR，
日志 `a100_unlock: P2P secure-option read override failed`。

## 3. HBM / L2 ECC（`ecc=1` 自动 / `2` 强制）

`ga100_ecc_enable[]` 共 11 条。RM 侧启用条件：InfoROM 的 EEN 对象声明 ECC 开启 +
硅片 subrevision ≥ 1（GA100 A01P，poison ECO）。

`ecc` 参数的三种结果（代码有意区分，不要混为一谈）：

| 取值 | 行为 |
|---|---|
| `0` | 完全不写 ECC 表 |
| `1`（默认，auto） | 板卡自述开启才写；任何拒绝都只 `dev_warn` 跳过，整笔事务继续 |
| `2`（force） | **只能覆盖"板卡自述关闭/没有 EEN"**（`-ENOENT`）这一类；subrevision 不足（`-EOPNOTSUPP`）与 InfoROM 读不到（`-EIO`）属于硬件前置失败，`ecc=2` 也不会写 |

| # | 地址 | 值 | 掩码 | 阶段 | 前置 | 校验方式 |
|---|------|-----|------|------|------|----------|
| 1 | `0x82380c` `FEAT_ECC_0` | `0x999999` | `0x111111` | payload（同一 launch） | EEN 判定通过 | 回读 masked |
| 2 | `0x823810` `FEAT_ECC_1` | `0x3ffebf` | `0x155415` | payload（同一 launch） | 同上 | 回读 masked |
| 3 | `0x82382c` `FEAT_ECC_2` | `0xf` | `0x5` | payload（同一 launch） | 同上 | 回读 masked |
| 4 | `0x9a0470` `FBPA_ECC_CONTROL` | `0x40`（bit6 SIDEBAND_EN） | `~0x40` | payload（同一 launch） | 同上 | 回读 bit6 |
| 5 | `0x9a1004` `FBPA_HBM_CFG0` | `0x200`（bit9 HBM ECC） | `~0x200` | payload（同一 launch） | 同上 | 回读 bit9 |
| 6 | `0x9a033c` `DRAM_MODE_4` | `0x3` | `~0x3` | payload | 前 5 条已落地 | 回读 masked |
| 7 | `0x9a0084` `FB_L2_ECC_CONFIG` | `0x1` | `~0x1` | payload | 同上 | 回读 |
| 8 | `0x17e318` `L2_DATA_CONFIG` | `0x1` | `~0x1` | payload | 同上 | 回读 |
| 9 | `0x17e21c` `L2_INPUT_QUEUE_CONFIG` | `0x1` | `~0x1` | payload | 同上 | 回读 |
| 10 | `0x823808` `FEAT_POISON_CONTROL` | `0x02000000` | `~0x03000000` | payload | A01P 起 | 回读 masked |
| 11 | `0x100b10` `NISO_SCRUB_PLM` | `0xffffffff` | 全写 | payload | 同上 | host 侧可扫 scrub |

**为什么这样写**：

- 熔丝默认把 ECC 关着，只在 **EEN（Enable ECC）请求**时才覆盖，避免和板卡自述冲突；
  `ecc=1` 时板卡不要求就跳过并打 `a100_unlock: ECC skipped`。
- `FBPA_ECC_CONTROL` 的 `MASTER_EN` 是**只读**位，所以只改 `SIDEBAND_EN`（bit6）。
- **前 5 条必须在同一次 Booter launch 里完成**：在它们之间重启 Booter 会让 Booter 自己的
  WPR 范围校验失败。`gu_recipe_prepare()` 把 ECC 块之前的 prefix 长度向上取整到 5 的倍数，
  使 ECC 块一定独占新的一次 launch，见 §6。
- 第 10 条：post-ECO GA100 把 `SM_TTU` 复用为 poison-disable 信号，于是改选
  `FEAT_POISON_CONTROL` 并清掉反向的 disable 位；老的 `GLOBAL_POISON_DIS` 熔丝在这些 revision
  上无效。
- 第 11 条开 NISO scrub 的 PLM，实际 scrub 走 `0x100b14 / 0x100b18 / 0x100b28 / 0x100b1c /
  0x100b20 / 0x100b24 / 0x100b2c` 这组寄存器（`scrub_via_dmactl = true`）。
  进度与异常都有独立日志：`a100_unlock: scrubbing %llu bytes of framebuffer`、
  `scrub progress=…`、`scrub coverage mismatch`、`scrub … timeout`。

## 4. Privileged PLM 表与交接（无条件）

`ga100_privileged[]` 共 **45** 条（`GU_WRITE` 必须回读命中，`GU_OPTIONAL` 允许"看起来不存在"）。
完整表很长，这里列出结构与实际地址：

| 组 | 地址 / 宏 | 值 | 类型 | 说明 |
|----|-----------|-----|------|------|
| 根 PLM | `0x9a0148` FBPA / `0x1fa7c4` WPR / `0x88ff4` XVE / `0x88ff8` XVE_C | `0xffffffff` | 必选 | 打开 FBPA、WPR、XVE 主机写权限 |
| 根 PLM | `0x88ab4` XVE_B | `0xffffffff` | 必选 | |
| 根 PLM | `0x823b00` FEAT2 / `0x8200fc` OPT / `0x8200d8` RECONFIG | `0xffffffff` | 必选 | feature override 与 option 块 |
| 调试口 | `0xc840` PJTAG / `0xc848` PJTAG_SEC | `0xffffffff` | 必选 | |
| 分块 | `XP3G_PLM(0..3)`、`XVE_D_PLM(0..2)`、`OPT_BLOCK_PLM(0xd0..0xf4 奇数步)` | `0xffffffff` | 可选 | 缺失不算失败，沿用 cmpunlocker 的容错 |
| ECC/MMU | `FEAT_ECC_PLM`、`0x1fa7c8` MMU_LOCK_CFG、`WPR_PLM_C0`、`WPR_PLM_D0` | `0xffffffff` | 可选 | |
| FBPA | `0x9a0168` FBPA_CONFIG_PLM / `0x9a3c7c` FBPA_HBMPLL_PLM | `0xffffffff` | 必选 | **运行期依赖**：mclk/idle 要通过它们写 NDIV 与 refresh |
| FBPA | `FBPA_PLL1_PLM`、`FBPA_PLL2_PLM` | `0xffffffff` | 可选 | 供运行期访问 HBM clock NDIV；该 bin 被 fuse 掉时不能拖垮事务 |
| SM-RECONFIG | `SM_RECONFIG_OVR(0..7)` | `0x000000ff` | 可选 | 受 `sm_reconfig` 控制（默认写）：8 个 GPC 各一个 TPC 使能覆盖，效果是**最后 4 个 SM 单元**（实测见下）。原地剔除，不改变它在表里相对 WPR1 的位置 |
| WPR1 | `0x1fa820` WPR1_HI ← `0`，`0x1fa81c` WPR1_LO ← `0x1ffffe00` | — | 必选 | **表尾**：后续每次 Booter launch 都要求 WPR1 放下 |

**怎么核对 `sm_reconfig`（实测）**：每条成功写入都会打 `a100_unlock: pass=n/M`，`M` 是本次
事务的总写入条数（`pass=M/M` 即最后一条）。但**不要用 `M` 差 8 当判据**——ECC 开启时配置
前缀会向上取整到一次 launch 的槽位边界（5 条），所以这张卡上实测 `sm_reconfig=0` 是
`M=61`，`=1` 按同一算法是 66，只差 5；只有 ECC 关闭（无取整）时差值才是 8。

可靠的判据是看地址：

```sh
sudo dmesg | grep "pass=" | grep -cE "target=0x820a4|target=0x820a5"
```

`sm_reconfig=1` 应为 8，`0` 应为 0。这一组寄存器不在 `probe` 的地址表里，读不到值，
上面这条是唯一直接的观测手段。

**效果怎么看（实测）**：这一组写的是每个 GPC 的 TPC 使能位图，效果体现在 SM 数量上。
用 CUDA 的 `MULTIPROCESSOR_COUNT`（属性 `0x10`）读，不要用 `nvidia-smi`——后者只报 SM 时钟，
根本不报 SM 数量：

```sh
python3 -c 'import ctypes as c; l=c.CDLL("libcuda.so.1"); l.cuInit(0); d=c.c_int();
l.cuDeviceGet(c.byref(d),0); v=c.c_int(); l.cuDeviceGetAttribute(c.byref(v),0x10,d); print(v.value)'
```

`sm_reconfig=1` 实测 **122**。注意 A100 80GB PCIe 规格表是 108、完整 GA100 die 是 128：
转换卡的熔丝自己定了一个下限，这个开关在它之上补最后 4 个，所以读数既不是 108 也不是 128。
`sm_reconfig=0` 时的读数**本仓库还没有记录**——该对照需要修改配置后冷启动，
读数 118 才能确认这 4 个单元。

交接表 `ga100_handover[]` 共 13 条：先复位 WPR/MMU-lock 范围
（`0x1fa808←0`、`0x1fa804←0x1ffff000`、MMU_LOCK_ADDR_HI/LO、`0x1fa80c←0x28`），
再用 `GU_HOST_LOCK_OPEN(plm)` 即 `GU_OPTIONAL_RMW(plm, 0, ~GU_PLM_HOST_WRITE)` 收回临时打开的
host 写权限（FBPA、XVE、`OPT_BLOCK_PLM(0xd0/0xdc)`、WPR_PLM_C0/D0、MMU_LOCK_CFG、WPR）。

**为什么这样写**：

- 表内容取自 cmpunlocker `2d10f891` 的 `sec2-postbl-plm-ss-cfg.patch` 的 plmTable，再补
  `pcie-gen2.patch`、`ecc-enable.patch` 涉及的 PLM。cmpunlocker 在这些后续 PLM 回读不到时也
  继续跑，所以这里同样标为 optional。
- **表里没有 `WPR_CFG_PLM`，也没有 `FEAT_PLM`**：GA100 的 selector / ECC override 都在 L3 由
  SEC2 payload 写，不需要向 host 打开 feature PLM。多开一个 PLM 只会扩大攻击面并让 handover
  多做无用功。
- PCIe 链路梯队与 BAR1 扩容**不在本表**，但它们并非"不做"：CMP 配方确实做，只是都不在
  这张交接表里。几何写在 boot 事务尾部的 suffix；BAR1 扩容在交还之前、走内核的资源路径；
  链路梯队**在运行期层**（`runtime/link.c`），因为 RM 自己的 PCIe init（devinit）会改写
  boot 时写的 PHY strap 影子，梯队只能在驱动 init **之后**把它们重放一遍。三者的层次、
  日志词表与回读字段见 [ARCHITECTURE.md §4b](ARCHITECTURE.md)，风险与判读见
  [RISKS.md R21](RISKS.md)。两项默认关闭（`pcie_gen=0`、`bar1=off`）；链路梯队有真机记录
  （`event=trained gen=4`），BAR1 扩容没有——实测过的机器 BAR1 窗口是固件预开的，
  模块自己的 resize 没有被走过。
- handover **刻意不锁** `0x9a0168`（FBPA config/status PLM）和 `0x9a3c7c`（HBMPLL PLM）：
  运行期层要在那之后继续通过它们写内存时钟与 idle NDIV。全 1 的 PLM 对 host 本来就读作"缺失"，
  所以所有 lock 都用 optional 形式。

## 5. 运行期：HBM 内存时钟与 idle governor

事务完成后卡交给 nvidia，BAR0 由驱动持有；下面这些写发生在**运行期层**，全部经过六道门之后由
workqueue 在持 device lock 时执行（六道门的定义见 [ARCHITECTURE.md](ARCHITECTURE.md)）。

| 地址 | 值 / 语义 | 阶段 | 前置 | 校验方式 |
|------|-----------|------|------|----------|
| `0x98bc90` `PLL_MC_CFG` | 多播：一次写全部 24 个 FBPA 实例 | 运行期 | gate 全过 | 回读 + LOCK 位 |
| `0x98bc98` `PLL_MC_COEFF` | 多播 NDIV（`0x0000ff00`），MDIV/PLDIV 保持 | 运行期 | FB stop 已握 | `status` 与 `mclk_mhz` |
| `0x1211fc` `PRI_FENCE` | serial-priv fence，多播后 `ndelay(20)` | 运行期 | — | 隐式 |
| `0x900000 + i*0x4000` | per-instance 读回（FBPA 实例 `i`，`A100_FBPA_MAX = 24`） | 运行期 | 实例 `+0x204` 可读且非 0 | 逐实例比对 COEFF |
| `0x10a7e0 / 0x10a7e4` | FB stop request / release（bit2） | 运行期 | 拥有 stop 所有权 | ACK `0x10a7c4` |
| `0x10a7c0 / 0x10a7c4` | FB stop output / input（ACK 侧） | 运行期 | 抢占所有权 | 超时 `A100_FB_WAIT_TRIES` |
| per-instance `+0x168`（绝对 `0x9a0168`）refresh PLM、`+0x2a0` REFRESH、`+0x310` software refresh | idle 时收紧刷新，`A100_IDLE_REFRESH = 48 << 3` | 运行期 | refresh PLM 未被锁 | 回读 masked |
| per-instance `+0x3c7c`（绝对 `0x9a3c7c`）HBMPLL PLM | 门控 NDIV 写权限 | 事务开、handover **不锁** | — | 被锁时 `-EACCES` |
| `0x10be00 / 40 / 80 / c0`、`0x10bf80` | PMU threshold、3 个 mask bank、control、count | 运行期 | control 读作 `2` | 覆盖率检查 |

**为什么这样写**：

- NDIV 合法区间 **30..80**，`0` 表示恢复启动 profile。频率按
  `f_MHz = 27 MHz × NDIV / MDIV / PLDIV` 推算（`A100_REF_CLK_MHZ = 27`）。
  写 PLL 只替换 `COEFF` 里的 NDIV 字段，**MDIV、PLDIV 与其余所有位一律保持**，
  这样不会顺带改掉别人设过的分频或旁路。
- 写走**多播**寄存器（一次覆盖所有实例，避免 24 次串行写之间的不一致），
  写完立刻 `0x1211fc` fence + `ndelay(20)`；**读**走 per-instance 的 `0x900000 + i*0x4000`
  逐实例确认，多播写、单实例读是这套寄存器对的用法。
- 改 PLL 前必须先取得 **FB stop 所有权**：request 位与 ACK 位分开（`0x10a7e0`/`0x10a7e4` vs
  `0x10a7c0`/`0x10a7c4`），拿到所有权才动 COEFF，release 后才允许 FB 重新被访问。
  所有权保证不会和 nvidia/GSP 的时钟切换抢同一时刻。
- **idle governor 是"计数器寄生"**：它不申请自己的 PMU 计数器，而是发现 RM 已经配置好的槽位
  （`0x10be40/80/c0` 三个 mask bank + `0x10bfc0` control + `0x10be00` threshold + `0x10bf80` count），
  要求总覆盖能盖住必需事件 `{0x00380081, 0x00700000, 0x00000007}`。
  **凑不齐就永远判定为 busy**，即 idle 永不触发，并打
  `a100_unlock: activity counter coverage missing`。这是刻意的保守设计：没有可信的活跃度证据
  就不降频。
- 轮询周期 20 ms（`A100_POLL_MS`）；`a100_hbm_idle_ms = 0` 时降到 1 s 慢轮询，只保留维护动作。
  降频/恢复日志：`a100_unlock: HBM NDIV now …`、
  `a100_unlock: HBM clock restored to the boot-time profile`、超频方向记 `OVERCLOCK:`。
- 若 `0x9a3c7c` / `0x9a0168` 两个 PLM 实际未打开（例如被别的固件重锁），host 写会得到
  `-EACCES`，卡进入 `mclk_blocked` 状态并停在 `status` 里；此时**需要 rebind 或重启**，
  模块不会在运行期反复重试。

## 6. 批次机制（`gu_recipe_prepare()`）

Booter payload 每次 launch 提供 **6 个写槽**，其中**最后 1 槽被执行器占用**以恢复 WPR2，
所以每次 launch 只能携带 **5 条配置写**（`GU_PAYLOAD_MAX_WRITES = 8` 是结构体上限）。

规则：

1. `selectors → privileged → p2p → ecc` 顺序展平成一条序列；
2. 每 5 条切一批，**不满的最后一批重复上一条**填满 5 槽（幂等、无害，省掉变长 payload）；
3. **prefix 长度向上取整到 5 的倍数**——即在 selectors/privileged/p2p 之后插入填充，
   保证 ECC 块的第 1 条一定是一次新 launch 的首槽，从而"前 5 条同属一次 launch"这条硬约束成立；
4. `slots < 2` 或 `slots > GU_PAYLOAD_MAX_WRITES` 直接 `-EINVAL`。

**为什么这样设计**：Booter 每次 launch 都会重做 WPR 范围校验，而 ECC 的 feature override 与
sideband 设置在"部分生效"状态下会让这个校验失败；把 ECC 块原子地塞进一次 launch 是唯一稳定的
做法。WPR2 必须由执行器而不是配置写来恢复，因此它固定占用最后一槽——这也是
`stage=flr` 之后 `post_wpr2` 能被读回核对的原因。

---

## 7. 关于 `FEAT_PLM`（`0x823804`）

**本模块不打开 `FEAT_PLM`，它不是任何功能的前置条件。**
`registers.h` 里有 `GU_FEAT_PLM_OFFSET = 0x823804` 这个常量，`ga100_privileged[]` 的 45 条里
**没有它**，`ga100_handover[]` 也不涉及它。同理没有 `WPR_CFG_PLM`。

原因：selector 与 ECC feature override 都由 SEC2 payload 在 L3 写入，SEC2 自身特权足够，
不需要给 host 开 feature 写权限。少开一个 PLM 就少一处需要 handover 收回的状态。
如果在别处（或旧文档）看到"`FEAT_PLM` 必须打开"的说法，那是错的。
