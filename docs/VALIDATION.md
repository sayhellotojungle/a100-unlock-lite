> 事实来源：源码 + 两轮真机实测（2026-12-03 与 2026-12-05，见下方"实测记录"）。未验证项已注明。
> **宿主侧配置 CLI（§11）已在目标机上跑通**（2026-12-03 第二轮部署：两卡机器，Debian 13，
> 驱动 615.71.09）：安装、`doctor`、`set --preset unlocked --targets detect`、`apply --dry-run`、
> 非 tty 拒绝、`apply --yes`、冷启动，之后 `verify` 与 `status` 全绿。§11 记录了该轮的实际输出。

# VALIDATION — 分阶段验收清单

从零到"这台机器上的解锁可以信"的顺序流程。**每个阶段都有"通过判据"**，不满足就停在原地，
不要跳步。每一项同时给出**失败时看哪里**。

约定：

- 所有 dmesg 串都取自源码里真实存在的字符串；`<bdf>` 形如 `0000:3b:00.0`。
- 本清单**不含任何性能/功耗/带宽目标值**。
- 首次真机运行前务必读 [RISKS.md](RISKS.md)，尤其 R1、R5、R8。
- 每次只改一个变量（一个模块参数、一个固件版本、一个驱动版本）。

---

## 实测记录（2026-12-03）

**环境**：转成 A100 80GB PCIe 的 CMP 170HX ×2（`10de:20b5`），Debian 13，
内核 6.12.118+deb13-amd64，驱动 615.71.09（open kernel module），IOMMU 在 BIOS 关闭。

| 项 | 结果 | 证据 |
|---|---|---|
| 开机事务 | 通过 | `a100_unlock: unlocked`（两张卡） |
| FP64 | 写入到位（驱动侧未验证） | `feat.ss0=0x88888888`、`ss1=0x8`、`readout_1=0`；未记录驱动侧算力观测 |
| ECC 写入 | 通过（硬件层） | `ecc_ctrl=0x20000061`（bit0 MASTER_EN + bit6 SIDEBAND_EN），`hbm_ecc=1`，scrub 80 GiB |
| ECC 可见性 | **不可能** | InfoROM 无 EEN；`GPU_QUERY_ECC_STATUS` 对 GA100 是 STUB。保护照常工作 |
| HBM 温度（空闲） | 53–58 °C | 仅作热风险参考（不构成 ECC 错误观测），社区边界 90/93 °C |
| P2P | 写入到位（双向通路未验证） | 事务 `matched=1`、host 回读 `0x821030 == 0`；未跑多卡 P2P 通路测试 |
| 显存超频 | 通过 | NDIV 56→64，`pll_coeff=0x00014001`，`mclk_mhz=1728` |
| 空闲降频 | 通过（但无收益） | 30 s 后 `pll_coeff=0x00011401`（NDIV 20, 540 MHz） |
| `nvidia-smi` 反映真实频率 | **否** | 全程报 1512 MHz（R10a） |
| 长时间高负载稳定性 | **未验证** | — |

**结论**：四项中证据最充分的是**显存超频**（寄存器回读与 sysfs 一致）；FP64 与 P2P 只证明
**配置已写入且回读匹配**，驱动侧与通路侧尚未观测；ECC 证明**配置写入成功且 scrub 完成**，
但**没有可观测性**，纠错是否发生无法验证。显存频率必须用 sysfs/寄存器判定，
不能用 `nvidia-smi`。这四项分别给结论，不合并为“全部验证通过”。

### 实测记录（2026-12-05，CMP 原生身份 + 64 GiB 几何 + Gen4）

**环境**：三张卡（两张真 A100 `10de:20b5` + 一张 CMP 170HX `10de:20c2`，挂在同一颗
PCIe switch 后面），`--cmp-geometry 64`、`--pcie-gen 4`、`bar1=off`。

| 项 | 结果 | 证据 / 未验证之处 |
|---|---|---|
| CMP 内存几何写 | **通过** | 64 GiB 配对来自该卡自己的 CFG1/LMR；解锁正常、卡随后正常驱动 |
| Gen4 链路梯队 | **通过（寄存器级）** | 一次启动内 `event=trained gen=4`，`status` 为 `link_ask=4 link_walk=1 link_gen=4`，两端 `LnkSta` 速率字段都是 4。**未做带宽 A/B**，所以这只到"训练到 Gen4 并被回读" |
| BAR1 | 够用，但**不是本项目造成的** | 窗口由固件预先开启；`bar1=off`，`gu_pcie_bar1_resize()` 一步都没有执行 |
| 运行期层 attach | 通过 | 三张卡 `bound=1 d0=1`，`mclk=`/`ndiv_src=` 都有值（说明轮询在跑） |
| `status` 表 | 一致 | `CMP_GEOMETRY` 那行的回读可能是 `—`：`stage=cmp-geometry` 滚出了环形缓冲区。**`—` 表示没有记录，不表示未写入** |

两条操作结论：**平台已经开启 BAR1 窗口时保持 `bar1=off`**（为已经足够的窗口承担一次
资源重排没有收益）；链路的判定读 `event=trained gen=` 与 `link_gen=`，容量与链路都
不由 `nvidia-smi` 反映。

### 两个实测中发现的问题

1. **模块被装成 `.ko.xz`，内核拒绝加载**（R16a）。现象是 `dmesg` 里一条 `a100_unlock`
   都没有、`lsmod` 也没有，但机器看起来完全正常。手动 `insmod *.ko.xz` 报
   `Invalid parameters`，解压成 `.ko` 后正常。
2. **`0x900168` 等 PLM 地址在本卡读回全 F**（R7）。按"读不到=没权限"处理会让整个
   时钟层永久失败；实际同一张卡的 PLL/refresh/几何/ECC 寄存器都可读。

---

## 0. 前置体检（5 分钟，别跳过）

- [ ] `lspci -nd ::0302` 显示 `10de:20b5`
- [ ] 该卡的 DMA 直通，两种状态任一即可：
      (a) `cat /proc/cmdline` 含 `iommu=pt`；或
      (b) 该卡不在任何 IOMMU 组里——`ls /sys/bus/pci/devices/<bdf>/iommu` 不存在、
      `ls -d /sys/kernel/iommu_groups/*` 为空、`dmesg` 无 `DMAR`/`IVRS`。
      BIOS 里关掉 IOMMU 时 (b) 成立，命令行**不需要** `iommu=pt`（实测这台就是这样）。
      判据是"DMA 直通"，不是"命令行里必须有那个参数"（R5）
- [ ] Secure Boot 关闭：`mokutil --sb-state`（或已按你的环境签名）
- [ ] 记下目标机当前的 nvidia 驱动版本：`cat /proc/driver/nvidia/version`
      → **这不是"必须等于 610.43.03"**。610.43.03 只是本模块固件包的来源版本；
        目标机装哪个驱动由你决定，但**兼容性只验证过实测记录里的 615.71.09 那一组**，
        其它版本按未验证组合对待，把实际版本写进实验记录，出问题时它是第一个怀疑对象
- [ ] 固件四件齐全：`ls -l /usr/lib/firmware/a100-unlock/610.43.03/`
      → `gsp_tu10x.bin`、`gsp_boot_ga100.bin`、`gsp_boot_desc_ga100.bin`、`booter_load_ga100.bin`
      （`falcon_loader.bin` 存在但模块不用）
- [ ] modprobe drop-in 生效：`cat /etc/modprobe.d/a100-unlock.conf`
      → 有 `softdep nvidia pre: a100_unlock`；`options a100_unlock targets=…` 出厂是**注释掉的**，
        需要你按自己的 BDF 取消注释（或写内核命令行），否则模块保持 inert
- [ ] 模块在 initramfs 内：`lsinitrd | grep a100_unlock`（dracut）或
      `grep -r a100_unlock /var/tmp/initramfs*`／对应发行版手段
- [ ] **安装的是未压缩的 `.ko`**（不是 `.ko.xz`）：
      `ls /lib/modules/$(uname -r)/updates/dkms/a100_unlock.*`
      → 只有 `a100_unlock.ko`。压缩版在部分内核上会以 `Invalid parameters` 被静默拒绝，
        模块从未加载而机器看起来正常（R16a）

**通过判据**：以上全部成立。
**失败时看哪里**：`targets` 为空 → 模块什么都不做（R15）；ID 不对 → VBIOS/熔丝前提不成立（R15）；
固件缺失 → 重跑 `sudo ./packaging/install.sh`（R6）；initramfs 里没有 → 检查
`packaging/boot/` 下对应发行版的 drop-in 是否安装并**重建过 initramfs**（R16）。

---

## 1. 编译与加载

### 1a. 编译验证（开发机，无需显卡）

- [ ] `./scripts/build-in-docker.sh` 成功，产出 `build/kmod/a100_unlock.ko`
      （每次构建前 `build/kmod/` 会被清空，结尾的 `modinfo` 精确指向本次产物，
      产物缺失 `exit 3`、`modinfo` 读不动它 `exit 4`——看不到上一次构建的 `.ko`
      冒充这次的结果）
- [ ] `modinfo -p build/kmod/a100_unlock.ko | grep -c '^parm:'` 输出 **13**，且这十三个名字是
      `targets`、`fma`、`sm_reconfig`、`ecc`、`p2p`、`cmp170hx_geometry`、`cmp170hx_cfg1`、
      `cmp170hx_range`、`pcie_gen`、`bar1`、`a100_mclk_ndiv`、`a100_hbm_idle_ms`、
      `a100_hbm_idle_ndiv`——少一个或多一个，说明模块和文档/CLI 不是同一版
      - `modinfo -p` 每行只有 `parm:<name>:<type>`，**它不暴露权限位**，所以在这台开发机上
        用 `modinfo` 是核不出"哪些只读"的。权限要到真机上、模块加载之后看：
        `ls -l /sys/module/a100_unlock/parameters/` 应是 **10 个 `-r--r--r--`**
        （`targets`、`fma`、`sm_reconfig`、`ecc`、`p2p`，加上 CMP 那五个
        `cmp170hx_geometry`、`cmp170hx_cfg1`、`cmp170hx_range`、`pcie_gen`、`bar1`——
        冷启动参数，故意不给运行期写入）
        加 **3 个 `-rw-r--r--`**（`a100_mclk_ndiv`、`a100_hbm_idle_ms`、`a100_hbm_idle_ndiv`）。
        那十个里出现 `rw-`，就是模块和文档/CLI 不同版（见 §11、RISKS R19）
- [ ] 且 `firmware=` 含上述 4 个 blob

**通过判据**：产物存在、无编译警告级别的异常、参数与固件清单齐全。
**失败时看哪里**：`make check-kbuild` / `make check-dkms-version` 的报错；dkms 构建日志
`/var/lib/dkms/a100-unlock/*/build/make.log`。

### 1b. 真机安装

- [ ] `sudo ./packaging/install.sh --dry-run` 输出的**七步**动作符合预期（编译 → dkms 源码树 →
      固件 → modprobe/initramfs drop-in → **安装 `a100-config` CLI**（见 §11）→ 重建 initramfs →
      收尾提示）
- [ ] `sudo ./packaging/install.sh` 成功
- [ ] **装完立刻确认文件真的在**：
      `ls -l /lib/modules/$(uname -r)/updates/dkms/ | grep a100_unlock`
      → 必须看到 `a100_unlock.ko`（不是 `.ko.xz`）。`dkms status` 说 installed
      **不算证据**：记录可以和文件系统脱节，之后每一步都不会报错（R16b）
- [ ] `lsinitramfs /boot/initrd.img-$(uname -r) | grep a100_unlock`
      → 必须能看到 `.../updates/dkms/a100_unlock.ko`（R16a）
- [ ] 管理 CLI 与共享库在位，且版本一致：
      `ls -l /usr/sbin/a100-config /usr/share/a100-unlock/lib/a100-common.sh`
      → 两个文件都存在；`a100-config doctor` 现在就该能跑（它只读，不需要 root）。
        缺其中一个，第 5 步没跑或跑了一半（见 §11）
- [ ] 重启后 `lsmod | grep a100_unlock` 有输出，且**时间戳早于 nvidia**（softdep 生效）

**通过判据**：模块在 initramfs 阶段就已加载；`dmesg` 出现 `a100_unlock: unlocked`。
**失败时看哪里**（按优先级）：

| dmesg 关键字 | 含义 |
|---------------|------|
| `a100_unlock: firmware load failed` | 固件缺失/版本不符（R6） |
| `a100_unlock: no targeted card present` | `targets` 为空（R15） |
| `a100_unlock: no supported card at` | device ID 不在 `cards[]`（R15） |
| `a100_unlock: already bound, left alone` | 加载顺序错了，nvidia 抢先（R16） |
| `a100_unlock: unlock failed` | 进入下面的阶段定位 |
| `a100_unlock: failure … error=… target=… value=… last_mmio=…` | 具体哪条寄存器写失败 |
| `a100_unlock: stage=handoff ret=` | 交还阶段的结果码，配合 `retained=` 一起看 |

---

## 2. 事务阶段推进（把 `unlock failed` 定位到某一步）

- [ ] 依次看到：`stage=claim` → `stage=layout` → `stage=dma` → `stage=gfw` → `stage=preos`
      → `stage=publish` → 逐条 `pass=…/…` → `stage=handover` → `stage=handoff` →
      `stage=resume-entry` → `a100_unlock: unlocked`
- [ ] `stage=fwsec` 在 GA100 上**早退**属正常
- [ ] 成功路径**不出现** `stage=flr`（FLR 只属于失败路径）

**通过判据**：走到 `unlocked` 且没有 `stage=flr`。
**失败时看哪里**：看最后一个 `stage=`：
`stage=dma`/`stage=preos` 失败 → 首先怀疑 `iommu=pt` 没生效（R5）；
`stage=gfw` 看 `wpr2=%#x:%#x`；`stage=preos` 看 `progress=`/`window=`；
`stage=handover` 看 `wpr2=`、`cmd=`、`devsta=`、`gsp_cpuctl=`、`chip=`；
出现 `firmware did not stop` 或 `handover refused` → 视为硬失败，**冷关机**后再试（R8/R9/R13）；
`resources retained=… quiesced=0` → 固件未静默，不要 rmmod（R9）。

---

## 3. FP64（`fma=1`，selector）

- [ ] 事务包含 selector 两条写（`0x82381c` / `0x823820`），无对应 `host write … wrote=… expected=… observed=…` 失配
- [ ] 驱动侧独立确认 FP64 不再降级（用你自己的基准/查询工具，不看本模块日志）

**通过判据**：**以驱动侧观测为准**——本模块只保证"写进去了并回读一致"，
不保证"驱动一定按它跑"。两条证据都成立才算通过。
**失败时看哪里**：`a100_unlock: privileged write target=0x82381c … matched=0` → selector 未生效，
检查 `fma` 参数与 privileged 表是否被 `0x823b00`/`0x8200fc`/`0x8200d8` 相关失败连带；
写全部命中但驱动侧仍是降级态 → 大概率是 GSP/RM 自己覆盖，参照 R3 的处理思路（本模块不重放）。

## 4. ECC（`ecc=2`，实测转换卡上必须用 2）

- [ ] `ecc=1` 启动：转换卡会得到 `ECC requested=disabled source=EEN absent` +
      `ECC skipped`，即板卡自述不要 ECC（InfoROM 无 EEN 对象）
- [ ] `ecc=2` 启动：依次出现
      `ECC silicon prerequisite met: subrevision=2 min=1` →
      `ECC forced although the board does not ask for it` → `hbm_ecc=1`
- [ ] scrub 完整走完（`stage=scrub bytes=0x1400000000 first=0x0 last=0x13fffff`，
      无 `timeout` / `coverage mismatch` / `register inaccessible`）
- [ ] 寄存器确认：`probe` 里 `top.ecc_ctrl = 0x20000061`（bit0 MASTER_EN、bit6 SIDEBAND_EN 都为 1）
- [ ] **不要用 `nvidia-smi` 判断 ECC**：它一定报 `N/A`，SRAM 计数器也是 `N/A`（R2）。
      这是 InfoROM 决定的，与 ECC 是否在跑无关（验证于 615.71.09，别的版本没测过）
- [ ] 记录空闲 HBM 温度：`nvidia-smi --query-gpu=temperature.memory`

**通过判据**：`hbm_ecc=1` + `sideband=1` + scrub 无异常 + `ecc_ctrl` 的 bit0/bit6 为 1。
ECC 的**可见性**不可得，这是 InfoROM 决定的，不是故障（R2）。

**为什么超频时必须留着 ECC（社区文档的结论）**：ECC 会捕获 93 °C 以上出现的静默边缘
单元 DED，且**不产生 Xid**；90 °C 以下杂散位噪声由 ECC 纠正，93 °C 以上出现真实错误，
与设定的频率无关。

**温度只能当热风险预防，不能当错误观测**：文档只给上述事实和 "keep the HBM cool"，
没给监控方法，也没公开那两个数字的测量条件。"看 `temperature.memory`、90 °C 警戒、
93 °C 以上停负载"是**本项目的推论**，用来避免把卡推到容易出错的温度；它**不能**告诉你
已经发生的单比特/双比特错误，也**不能**替代你对自己计算结果做的校验。边界值别当硬阈值。

**失败时看哪里**：
`ECC refused (...): the silicon/InfoROM prerequisite failed and ecc=2 cannot override it`
→ 硅片 subrevision < 1 或 InfoROM 读不出来，`ecc=2` 也救不了（R2）；
`a100_unlock: cannot read ECC request from InfoROM: %d` / `inforom read failed: error=… magic=… size=…`
→ InfoROM 读取本身失败；
`ecc stage=%s … valid=%u readout=%#x control=%#x hbm=%#x ltc=%u dram=%u sideband=%u hbm_ecc=%u`
→ 这条就是 ECC 判定现场：`readout` 对应 `0x823814`（bit15 LTC / bit16 DRAM），
`hbm_ecc` 对应 `0x9a1004` bit9，`sideband` 对应 `0x9a0470` bit6。

## 5. P2P（`p2p=1`）

- [ ] `dmesg | grep 'PCIe P2P mailbox permissions and read override enabled'` 命中
- [ ] 双向 P2P 通路在你自己的测试下工作（多卡机器上跑你惯用的 P2P 验证）

**通过判据**：**必须**看到那句成功日志——它是 host 侧回读 `0x821030 == 0` 的硬校验结果。
**失败时看哪里**：`a100_unlock: P2P secure-option read override failed` → 8 条写里有一条没落地，
或 trap 30 武装后仍读到非 0；此时模块已写 `0x122678 = 0` 拆 trap 并让整笔事务 `-EIO`（R14）。
用 `p2p=0` 先验通其它功能，再单独开 `p2p=1` 复现；对照 FEATURES §2 的顺序表逐条查
`host write … target=0x1224xx` 的失配行。

## 6. 内存时钟（`a100_mclk_ndiv`）

- [ ] `/sys/kernel/a100_unlock/` 与每卡子目录存在：
      `<pci_name>/{mclk_ndiv,mclk_mhz,status,probe}`
- [ ] 默认（`a100_mclk_ndiv=0`）下 `mclk_mhz` 就能读到启动频率且 `mclk_valid=1`
      → 实测 1512 MHz / NDIV 56。这一项曾经恒为 0，因为 profile capture 在
        per-instance PLM 读回全 F 时就退出了（R7）
- [ ] `echo 64 > …/mclk_ndiv` → `dmesg` 出现
      `HBM NDIV now 64 (1728MHz) coeff=0x00014001`，`mclk_mhz` 变 1728
- [ ] `echo 0 > …/mclk_ndiv` → `dmesg` 出现 `HBM clock restored to the boot-time profile`，
      `mclk_mhz` 回到 1512
- [ ] `echo 100 > …/mclk_ndiv` → 被拒，并有
      `a100_unlock: ignoring a100_mclk_ndiv=…, valid values are 30..80 or 0`
- [ ] 上调方向出现 `OVERCLOCK: HBM NDIV 56 -> 64 (1512MHz -> 1728MHz, stock 1512MHz)`
- [ ] `…/probe` 里的 `inst0.pll_coeff` 与 `mclk_mhz` 一致（寄存器级交叉验证）
- [ ] **`nvidia-smi` 不会跟着变**（始终 1512 MHz）——这是预期，不是失败（R10a）

**通过判据（关键）**：断言对象是 **`mclk_mhz`、`status` 和 `probe` 里的 `pll_coeff`**，
**不是** `mclk_ndiv`（读回的是目标值，R10），**也不是 `nvidia-smi`**（RM 的显存频率是固定
报告值，R10a）。`mclk_mhz` 应等于 `27 MHz × NDIV / MDIV / PLDIV`；实测本卡 MDIV=PLDIV=1。
**失败时看哪里**：
`mclk_ndiv` 变了而 `mclk_mhz` 不动 → 先看 `status` 是否 `mclk_blocked`，再看 `probe` 里
`inst0.pll_coeff` 有没有跟着变（没变 = COEFF 写被丢弃 → R7 的门没开）；
`runtime layer did not attach` / `runtime layer unavailable (%d), clock and idle knobs disabled`
→ 运行期层没起来，检查 `runtime layer ready` 是否出现过；
长时间不过门 → 六道门之一（nvidia 未绑定 / 非 D0 / MEMORY 位丢失 / `0x118234` 低字节≠`0xff` /
`0x111240 & 7` 不在 `{3,5}` / 非 runtime-active）。
不要在 30..80 内盲扫到边界（R12，无 VCO 校验）。

## 7. HBM idle governor（`a100_hbm_idle_ms` / `a100_hbm_idle_ndiv`，默认关）

- [ ] 默认 `a100_hbm_idle_ms=0`：governor 不运行，`status` 里 `idle=0`，频率不下降
- [ ] 显式开启：`echo 30000 > /sys/module/a100_unlock/parameters/a100_hbm_idle_ms`
      → 空闲 30 s 后 `mclk_mhz` 降到 NDIV 20（540 MHz），`probe` 里 `pll_coeff=0x00011401`，
        `refresh` 间隔从 `0x30` 变成 `0x180`
- [ ] 产生 HBM 流量后，`mclk_mhz` 在轮询（20 ms）内回到 busy 频率
- [ ] `echo 0` → 下一轮慢轮询内（≤1 s，且要求设备可访问）恢复 busy 并停止采样；
      注意这不是同步动作，写参数本身不触发一次转换

**通过判据**：功能上双向可见；但**默认不开**。A100 的 HBM 不会随频率降压，降频省不到电，
只多出两次停/启帧缓冲（见 `main.c` 里 `a100_hbm_idle_ms` 的说明）。
**失败时看哪里**：`dmesg | grep 'activity counter coverage missing'` ——
命中就说明 PMU 计数器覆盖凑不齐（必需 `{0x00380081, 0x00700000, 0x00000007}`），
governor **永久判 busy**、idle 永不生效（R11）。这时保持默认关闭即可，
不要靠调小 `idle_ms` 去逼它，也不要去改 `0x10b*` 计数器。
若日志全无，先确认运行期层 attach（§6）与 `a100_hbm_idle_ms` 当前值。

## 8. 稳定性（长时间与压力）

- [ ] 24 小时负载下 `dmesg` 无新增 `a100_unlock:` 错误行（尤其 `failure`、`unlock failed`、
      `scrub … timeout`、`mclk_blocked`）
- [ ] 运行期层没有反复重启：`runtime layer ready` 只出现一次，`runtime layer stopped` 不应出现
- [ ] ECC 错误计数（驱动侧口径）保持在你可接受的水位（判据由你的用例定义，本文不给数字）

**通过判据**：无新增错误行、运行期层稳定、无 ECC 错误增长。
**失败时看哪里**：
`a100_unlock: runtime layer stopped` → 设备被解绑或掉出 D0，查 PCIe/供电与 `pcieport` AER；
`optional privileged write … readable=0` 属正常噪声，可忽略；
任何 `ecc stage=…` 复现 → 回 §4；
`host write … wrote=… expected=… observed=…` → 该位被别人改回，找并发写者。

## 9. S3 / 挂起恢复

- [ ] `systemctl suspend` → 唤醒
- [ ] 唤醒后 `dmesg | tail` 检查运行期层状态
- [ ] 唤醒后重读 `mclk_mhz` / `status`，确认 NDIV 覆盖是否仍生效

**通过判据（现实）**：唤醒后系统正常可用即算通过第一步；
"NDIV 覆盖仍生效"**不作为**通过条件——这条路径本身未证实（R4）。
**失败时看哪里**：`a100_unlock: runtime layer stopped`、或 gate 长期不过
（`0x118234` 低字节 ≠ `0xff`、`0x111240 & 7 ∉ {3,5}`）→ 说明 S3 后拿不到重新解锁窗口。
处理：`remove` + `rescan` 重绑，或重启；生产上把 S3 当不支持（R4）。
注意：**S3 之后不会重放 SEC2 事务**。唤醒时 `PM_POST_SUSPEND` 只把该卡标成
`resume_lost=1` 并打一条一次性告警，不写任何寄存器；要重新应用只能冷启动
（或由你在外部明确 rebind）。

## 10. 回滚

- [ ] `sudo ./packaging/remove.sh` 成功（先看 `--dry-run`，它是七步）
- [ ] `/etc/modprobe.d/a100-unlock.conf` 已消失；重建 initramfs 后 `lsinitrd | grep a100_unlock` 为空
- [ ] **引导器里的参数已被剥离**（第 3 步）：
      `grep -n 'a100_unlock\.' /etc/default/grub` 为空，且
      `grep -n 'a100_unlock\.' /boot/grub/grub.cfg` 也为空——生成物才算，只改源文件不算
      （这一步走的是和 `a100-config apply` 同一套库函数：备份 → 原子写 → 重新生成 →
      回读校验，校验不过就恢复备份）
- [ ] **CLI 与共享库已删除**（第 4 步）：`/usr/sbin/a100-config` 和
      `/usr/share/a100-unlock/lib/a100-common.sh` 都不在；空掉的目录用 `rmdir`
      收尾而不是 `rm -rf`，所以里面还留着陌生文件时目录会被保留并告诉你
- [ ] **配置文件按你的选择处理**：默认连 `/etc/default/a100-unlock` 一起删；
      加了 `--keep-config` 则保留（打算重装、或想留下"当时到底开了什么"的记录时用这个）
- [ ] 降级情形要认得：共享库缺失（你先手工删过 `/usr/share/a100-unlock/`）时，剥离那一步
      **只警告、不中断卸载**，此时 token 一定还留在 `/etc/default/grub` 里，
      按它打印的清单手工删除并手工重跑 `update-grub`；后端不是"`/etc/default/grub` +
      `update-grub`"这一种时同样只警告不中断（RISKS R17）
- [ ] 重启后 `lsmod | grep a100_unlock` 为空，nvidia 正常加载、机器正常可用
- [ ] 回到"未解锁"状态后，工作负载仍能正常跑（说明系统不依赖解锁）

**通过判据**：模块不再加载、initramfs 干净、`/etc/default/grub` 与生成物里都没有
`a100_unlock.*`、机器完全正常。
**失败时看哪里**：
`rmmod` 报 in use 且 `resources retained=… quiesced=0` → 上次事务留下未静默的固件，
**不要**强删，直接冷关机后再执行回滚（R9/R8）；
initramfs 里仍有模块 → 对应发行版的 drop-in 未被 remove.sh 清掉，或忘了重建 initramfs（R16）；
`/etc/default/grub` 里还剩 `a100_unlock.*` → 剥离那一步被跳过了（库缺失或后端不认识），
手工删掉这些 token 再跑一次 `update-grub`，然后 `grep` 生成物确认。

本模块不改 VBIOS、不改熔丝，也不自带改 bootloader 的行为，所以**断电就是最终退路**：
寄存器状态随掉电清掉，卡回到未解锁状态，不需要刷回任何东西。
**唯一的例外是宿主侧**：`a100-config apply` 会写 `/etc/default/grub` 并跑 `update-grub`，
`remove.sh` 第 3 步也会（为了剥离已删模块的参数）。这两处动的都是发行版自己的引导配置，
不碰 VBIOS/熔丝，回滚它靠的是 `/var/backups/a100-unlock/` 里的备份而不是断电，
详见 §11 与 [RISKS.md R17](RISKS.md)。

---

## 11. 配置 CLI 的验证

> **状态：24 个离线测试全绿，并已在目标机（两卡，Debian 13 / 6.12.118 / 驱动 615.71.09）
> 上完整执行过一轮。**
> 本节描述“应该看到什么”；24 个离线用例运行在 `A100_ROOT` 假根目录里
> （`update-grub` 与 `lspci` 是桩），真机验证补充了它们未覆盖的部分：真实
> `update-grub`、真实 `/boot/grub/grub.cfg` 生成物、真实 sysfs 权限，以及一次冷启动。
> 交互式提问本身仍未验证（真机验证使用非 tty 拒绝与 `--yes` 两条路径）。
>
> 目标机实测结果（2026-12-03）：
>
> - `doctor` 全绿，后端确认为 `/etc/default/grub + /usr/sbin/update-grub`。
> - `set --preset unlocked --targets detect` 报 `detected 2 card(s) with 10de:20b5:
>   0000:41:00.0,0000:81:00.0`，配置文件写入 5 个键。该输出为当时的 CLI 版本原文：
>   该版本的检测只扫 `10de:20b5`；当前版本列出三个身份，见 CONFIG.md「Why
>   `--targets detect` emits full BDFs」。
> - `apply --dry-run` 的 diff 与预期逐字一致；无 `--yes` 且非 tty 时拒绝并 exit 1，文件未动。
> - `apply --yes` 写入后 `/proc/cmdline` 五个参数齐全，`grub.cfg` token 齐全，
>   备份 `grub.20261203T135220Z`，`/etc/default/grub` 仍为 `644 root:root`。
> - 冷启动后：`pass=66/66`（`sm_reconfig=1` 的正确条数）、两卡 `unlocked`（2.2 s / 3.1 s，
>   均早于 nvidia 的 5.6 s）、五个冷启动参数在 sysfs 为 `-r--r--r--`、三个运行期为 `-rw-r--r--`、
>   `verify` 与 `status` 全绿。
> - 期间修掉三个真机才暴露的缺陷：`status` 对未配置运行期键的假警报、`cmd | grep -q` 在
>   `pipefail` 下把"存在"读成"不存在"（让 `verify` 误报 initramfs 缺模块）、以及被前者
>   掩盖的 `runtime layer` 误报警告。
> 命令语义、键表与误用后果在 [CONFIG.md](CONFIG.md)；这一节只讲验收。

### 11a. 装机后先跑 doctor（只读，不需要 root）

- [ ] `sudo a100-config doctor` 全绿，至少这几行必须是"通过"而不是警告：
      - `引导器后端：/etc/default/grub + update-grub` —— 这是 `apply` 敢不敢干活的前提；
        打成 `引导器后端不可用，apply 会拒绝执行：` 并列出探测到什么（`grub2-mkconfig` /
        systemd-boot 条目 / 缺 `update-grub`）时，`apply` 一定拒绝（RISKS R17）
      - `已安装 CLI: /usr/sbin/a100-config` 与 `已安装共享库: /usr/share/a100-unlock/lib/a100-common.sh`
        —— 少一个就是 `install.sh` 第 5 步没跑完
      - `版本 …（内嵌 …）` + `dkms 源码树在位` + `dkms.conf 认得 a100-unlock`
        —— 三行连起来是"脚本、暂存源码、已装模块同一版"。任一行报"脚本和已安装模块不是
        同一版"就停下，先解决版本错配
       - `the log has no unknown-parameter complaints` —— 模块不认识的 `a100_unlock.*`
         参数会被内核**静默忽略**，这行日志是唯一证据；出现 `unknown parameter`（`r_fail`）
         通常是参数名和模块版本不匹配，去核对 `/usr/src/a100-unlock-*/main.c` 的 `module_param`
 - [ ] `a100_unlock is loaded`。注意 doctor 对"未加载"只给**警告**，
       是 `verify` 在"配置要求解锁而模块没加载"时判**失败**（指向 R16）——别因为 doctor
       全绿就以为模块起来了
 - [ ] 允许出现的合理警告只有这几类：`/etc/modprobe.d/a100-unlock.conf` 里有生效的
       `options` 行（两条通道会叠加，见 CONFIG.md §5）、模块尚未加载时"没有 sysfs 参数目录"、
       以及读不到内核日志时那条"无法检查参数名是否被模块接受"

**通过判据**：无 `失败` 项；结尾是 `doctor passed`（可以带警告）。
**失败时看哪里**：结尾那行 `a100-config: doctor 发现 N 个问题（M 项警告）`；
`a100-config version` 报的库路径不对 → 共享库没装或在别的位置。

### 11b. `status` 的列怎么读

`sudo a100-config status` 每个键一行，五列：第一列是开关名，后四列是数据。

| 列 | 来源 | 读法 |
|---|---|---|
| `CONFIG` | `/etc/default/a100-unlock` | 你的**意图**。`(default)` = 文件里没这个键，跟随模块默认 |
| `THIS BOOT` | `/proc/cmdline` | 这次开机**真正带上**的参数。`-` = 没带 |
| `READBACK` | 模块自己的 sysfs 属性与 `dmesg` | 有回读点的东西。`-` = **这一项没有回读路径**，不是"读到空" |
| `MATCH` | 前三列比对 | `✓` / `✓ default` 一致；`⚠ config changed, not applied`；`⚠ applied, needs a reboot`；`⚠ in this boot, not in config` |

- [ ] `-` 的含义先确认清楚：`SM-RECONFIG` 那一行的 `READBACK` **永远是 `-`**，
      因为 SM-RECONFIG 没有任何寄存器回读路径（见 FEATURES §4）。看到 `-` 不要当失败
- [ ] `TARGETS` 行的 `THIS BOOT` 如果显示 `(modprobe) …`，说明值来自
      `/etc/modprobe.d/a100-unlock.conf` 那条**另一条下发通道**，不是内核命令行
- [ ] 刚 `set` 完（没 apply）时，被改的冷启动键应显示 `⚠ config changed, not applied`
- [ ] 刚 `apply` 完（没重启）时应显示 `⚠ applied, needs a reboot`
- [ ] 冷启动键全部 `✓`、运行期键没有"运行期值与配置不一致"的警告，才算这一层过了

`status` **只读不写**：它不会替你 apply，也不会替你写 sysfs。

### 11c. `apply` 的双重确认（这是最关键的一条）

`apply` 报告成功**不等于**这次启动带上了参数。两件事分开看，一个立刻可查、一个要重启后才变：

- [ ] **apply 之后立刻**查生成物（不需要重启）：
      `grep -n 'a100_unlock\.' /boot/grub/grub.cfg`
      → 每个配置文件要求的参数都应在里面，值和 `a100-config status` 的 `CONFIG` 列一致。
      `apply` 的回读校验核对的就是这个文件，所以这一条不通它根本不会报成功
- [ ] **重启之后**查内核命令行：`cat /proc/cmdline`
      → 同一个 `a100_unlock.*` 集合。**在重启前它是不会变的**，重启前看到旧值不是失败
- [ ] 两条都通过，再跑 `sudo a100-config status`，那几行应全部 `✓`
- [ ] 冷启动四个键（`fma`/`sm_reconfig`/`ecc`/`p2p`）改动后必须**完整断电**重启，
      不能只 `reboot`（R10/R8）

**通过判据**：`grub.cfg` 与 `/proc/cmdline` 两侧都读到期望参数，且 `status` 全 `✓`。
**失败时看哪里**：
`grub.cfg` 里没有 → `apply` 是否真的执行了（`--dry-run` 什么都不写）、
`/etc/default/grub` 的 `GRUB_CMDLINE_LINUX` 是否被别的机制覆盖、
`update-grub` 是否失败过（失败会自动恢复备份并重新生成，见下条）；
生成物里出现**不属于本工具**的 `a100_unlock.*`（例如来自 `/etc/grub.d/40_custom`）→
`apply` 只警告不回滚，那是别人的东西，得你自己决定留谁；
`grub.cfg` 有、`/proc/cmdline` 没有 → 只是没重启，或者改的是 `GRUB_CMDLINE_LINUX_DEFAULT`
之外的变量而引导器没吃进去。

### 11d. `--dry-run` 应该看到什么

- [ ] `sudo a100-config apply --dry-run`：打印后端判定、`GRUB_CMDLINE_LINUX` 的
      before/after、新增与被剔除的 `a100_unlock.*` token，以及"将要执行"三条
      （备份到 `/var/backups/a100-unlock/grub.<UTC 时间戳>`、原子写哪个文件、跑哪个命令），
      最后一行是 `dry-run：没有写入任何文件，也没有执行 update-grub`
- [ ] 且**真的什么都没发生**：备份目录不新增文件（对比 `ls /var/backups/a100-unlock/`）、
      `sha256sum /etc/default/grub /boot/grub/grub.cfg` 前后一致、`status` 的判定不因它改变
- [ ] `--dry-run` **不问**确认问题、不需要 `--yes`、不需要 tty
- [ ] 已有 `set --dry-run` / `apply --dry-run` 之外没有别的写路径：`status`/`verify`/`doctor`
      任何时候都不写文件

### 11e. `sudo a100-config verify` 的通过判据

开机后跑 `verify`，通过的条件是这些行**全部**为通过项、结尾 `verify passed`
（可以带警告但不能有失败项）：

- `a100_unlock is loaded` —— 而不是只有 `dkms status` 说装过（R16b）
- 模块文件在位：`a100_unlock.ko`（若只有 `.ko.xz` 会警告，见 R16a）
- `dmesg: a100_unlock: unlocked × N`（配置要求解锁而日志里没有它 = 失败）
- `事务步骤 pass=M/M` —— 分子分母相等才算通过；不相等就是有条寄存器写没命中
- `the config matches this boot` —— 逐键比对 `/etc/default/a100-unlock` 与 `/proc/cmdline`；
  冷启动键不一致 = 失败（"apply 了吗？重启了吗？"），运行期键不一致只是警告
- `initramfs: <当前内核的镜像>` 且里面有 `a100_unlock.ko` —— 否则模块赶不上 nvidia 之前（R16）
- 反向信号：日志里出现 `a100_unlock: unlock failed` 直接判失败；
  出现 `runtime layer` 相关行会警告"mclk / hbm_idle 这些运行期开关是死的"

### 11f. CLI 自身的测试怎么跑（不需要 root、不需要显卡）

```sh
docker run --rm -v "$PWD":/w -w /w bash:5 bash packaging/tests/test-a100-config.sh
```

- [ ] 没有 Docker、但有 WSL 时，一条命令跑完这一节的离线部分和 §1a 的编译部分：
      `scripts/verify-in-wsl.sh`。它不需要 root，也不需要显卡：CLI 用例、`make check-kbuild`、
      真编译、shellcheck、`modinfo -p` 参数数，五项一次给结论。两处需要在汇报中说明：
      编译所用的 `linux-headers-*` 由脚本自行探测并打印版本，**它不等于目标机的内核**；
      而且全绿只说明这份树自洽且能编译，硬件结论仍然要回到 §3 的判据

- [ ] 结尾 `24 passed, 0 failed`。这 24 个用例覆盖：preset 只写四个冷启动键、`--dry-run`
      什么都不写、`apply` 保留用户自己的参数、幂等、剔除配置文件不再要求的 token、
      无后端/多后端时拒绝、非 tty 且无 `--yes` 时拒绝、非法值在写入前被拒、`detect` 只写完整 BDF、
      `status` 报“待重启”、运行期键立刻写入 sysfs 并遵守 `--once`、回读不符时恢复备份、
      外来 token 只警告、`verify`/`doctor` 给结论而不是命令转储、CMP 那几个开关能把 token
      送进引导器，以及 `verify` 对梯队的判读——训练成功 / 因不独占而跳过 / 特权窗口丢失 /
      配置空间在重训练中失联 / 判定行被日志覆盖后只剩 `ladder-done ret=`。测试数据带
      `pci_info()` 的完整前缀，因此按卡归因同样在被测范围内
- [ ] 想在开发机上直接观察它的行为，用假根目录：
      `A100_ROOT=/tmp/fakeroot packaging/a100-config apply --dry-run`

**通过判据**：24/24 通过。
**失败时看哪里**：测试里 `expect_*` 打印的期望值与实际值。
注意这条命令**证明不了**真机行为：`update-grub` 和 `lspci` 是桩，
sysfs 是假的，交互确认本身（stdin 来自文件，因此不是 tty）未覆盖。
所以 11a–11e 不能被 CI 代替。

---

## 12. CMP 专属：内存几何、BAR1、Gen4 链路梯队

这三件事只作用于 CMP 配方（`0x20c2` / `0x2082`）。报成 `10de:20b5` 的卡走 A100 配方，
三个都不做。机制见 [ARCHITECTURE.md §4b](ARCHITECTURE.md)，风险见 [RISKS.md R21](RISKS.md)。

### 12a. 内存几何（`--cmp-geometry`，已实测）

- [ ] `sudo a100-config set --cmp-geometry 64`（或 `auto`）→ `apply` → **断电冷启动**
- [ ] `dmesg | grep stage=cmp-geometry` 给出该卡选用的那一**对**（`name=` 是配对名，
      不是容量数字）；两张同型号卡可能选用不同的配对，因为配对取自各自的 CFG1/LMR
- [ ] `pass=` 的分母随之变大：CMP 带几何配对时是 **72/72**（`sm_reconfig=0` 时 67/67）。
       几何的两条写在 Booter 的发射边界上成对生效，边界之前的填充也计入步数

**通过判据**：存在 `stage=cmp-geometry` 行，且卡能被驱动正常带起。
**不算通过的情形**：因为 `status` 的 `CMP_GEOMETRY` 行是 `—` 就认为没有写入——那只是日志行
滚出了环形缓冲区。**注意**：驱动报告的容量取决于 VBIOS 与 InfoROM，不会因为这对寄存器而变大。

### 12b. BAR1（`--bar1 on`，未实测）

**前置**：先确认平台提供的窗口是否足够。`a100-config status` 的 `BAR1` 行读取
`bar1_mib=`，即**内核实际分配到的**大小。已经 ≥ 显存的，**保持 `bar1=off`**：
该路径会触发内核的资源重排，而它尚未在真机上验证过。

- [ ] 冷启动后 `dmesg | grep stage=bar1` 应有一行 `event=result … size_mib=… covers_fb=1`
- [ ] 没有该行而 `bar1_mib=` 已经很大 = 窗口由固件提供，模块未执行任何操作（这是正常状态）
- [ ] `event=unavailable` = 固件或桥不支持 resizable BAR，BAR1 保持 BIOS 分配的大小，不是失败

**不算通过的情形**：把 `status` 中的大 `bar1_mib=` 当作“本模块扩容成功”。必须有
`event=result` 才能对应。

### 12c. Gen4 链路梯队（`--pcie-gen 4`）

**已实测**：CMP 170HX 原生身份，上游是 PEX880xx 下行口，卡空闲。一次冷启动内打出
`event=trained gen=4`，`status` 为 `link_ask=4 link_walk=1 link_gen=4`，两端 `LnkSta` 的
速率字段都是 4。**带宽 A/B 未做**，所以这句话的完整含义是“链路训练到 Gen4 并被回读”，
不是“实测跑在 Gen4 带宽上”（判据见下面第 4 条，风险见 R21）。

梯队把判读所需的读数印在同一次启动里：两端各自的速率向量（`card_fuses=` /
`port_fuses=`）、两端的 `lnkctl2=` / `lnkctl3=`（在 `ladder-start` 与每条拒绝行上）、
`event=ask-refused`、以及 `was=` / `found=` / `peak_gen=`。

先做三项不需重启即可完成的前置检查，它们决定第一次上机应期待哪一行日志：

```sh
lspci -vvv -s <bdf>    | grep -E 'LnkCap2|LnkSta:'   # 卡的熔丝：必须包含 16GT/s
lspci -vvv -s <上游口> | grep -E 'LnkCap2|LnkSta:'   # 端口的能力：决定上限来自卡还是端口
lspci -t                                            # 上游口下是否只有这一个设备
```

- CMP 的 `LnkCap:` 传统字段停在 `5GT/s` 是**正常的**（它不反映真实能力），判熔丝只看 `LnkCap2`
- 上游口下还有别的设备 → 模块会打 `event=ladder-skipped reason=link-not-exclusive` 并什么都不做。
  这是设计（重训练会打断该链路上的全部设备），不是失败，但需要记录没有 Gen4 的原因

然后**只对一张卡**开启，其余留在 Gen2 作为对照组：

```sh
sudo a100-config set --pcie-gen 4 && sudo a100-config apply   # 然后断电冷启动
sudo dmesg | grep 'stage=link'
```

**按顺序读三遍，每遍都有明确判据**：

1. **特权窗口是否仍然有效**：对比 `event=ladder-start` 与紧随其后的 `event=phase-a` 的
   `lnkcfg0=` / `cya0=` / `plrate=` / `ovr=`。**已变化** → 本模块的写在驱动 init 之后仍然有效。
   **未变化**，或直接出现 `event=priv-refused wrote=… readback=…` → 窗口被 RM 收回，PHY 侧的写
   全部失效。此时需要修改的是梯队的**放置时机**，与槽位、线缆或 BIOS 无关。
2. **目标速率是否留在寄存器里**：出现 `event=ask-refused want=genN card_lnkctl2=… port_lnkctl2=…`
   说明写在总线之后寄存器没有保持那个值。速率变化只有在**两端都在要求**那个速率时才可能发生，
   所以此时紧随其后的那条拒绝行不能作为“槽位拒绝 Gen4”的证据——需要查的是那个寄存器的另一个
   所有者（端口上通常是 `pcie_bwctrl`），不是机箱。
3. **判定行**：`event=trained gen=4` 是成功。`event=capped trained=gen3` 且 `port_fuses=gen4`
   是“16GT/s 均衡未在 retimer 路径上保持”（板级问题）；`event=fallback trained=gen2` 看
   `port_fuses=`：端口是 2 → 槽位或 BIOS，端口是 4 → 卡或板。
   **`fallback` 的 `trained=` 必须读取**：失败的梯队可能把链路停在比初始更低的一档。
   `peak_gen=` 与 `found=` 一起读：`peak_gen=` 等于 `found=` 说明链路从未离开过原档，
   高于 `found=` 说明它动过又被拉回——这两件事在只读 `LnkSta` 的日志里是同一个样子。
4. **带宽 A/B**（`nvbandwidth` 或 `scripts/p2p-copy-test.py`）。只有这一步能证明“运行在 Gen4”；
   前两步只证明“配置成功并被回读”。挂在 switch 后面时端到端受最窄一跳限制，
   `trained gen=4` 而带宽没有提升的正确结论是“路径受限”。

**不重走**：一次驱动初始化只执行一次（`link_walk=1` 之后再看到 `link_gen` 下降也不会重训练）。
掉卡的处置是断电冷启动，不是再次执行梯队。

**回退**：`sudo a100-config set --pcie-gen default`（必要时 `--bar1 default`）→ `apply` →
断电冷启动。这些全是易失寄存器，无需擦除任何持久状态。

---

## 附：dmesg 关键字速查（全部为源码中真实存在的串）

| 串 | 出现处 / 含义 |
|----|----------------|
| `a100_unlock: unlocked` | 事务成功收尾 |
| `a100_unlock: unlock failed` | 事务失败收尾 |
| `a100_unlock: firmware load failed` | 固件缺失/版本不符（R6） |
| `a100_unlock: PCIe P2P mailbox permissions and read override enabled` | P2P host 回读校验通过 |
| `a100_unlock: P2P secure-option read override failed` | `0x821030` 回读非 0 → 拆 trap → 整笔 `-EIO`（R14） |
| `a100_unlock: ECC skipped` | 板卡未要求 ECC（R2） |
| `a100_unlock: HBM NDIV now` | NDIV 已下发 |
| `a100_unlock: HBM clock restored to the boot-time profile` | `mclk_ndiv=0`，恢复启动 profile |
| `a100_unlock: OVERCLOCK:` | 目标 NDIV 高于 boot-time NDIV |
| `a100_unlock: activity counter coverage missing` | PMU 覆盖不足 → idle 永不生效（R11） |
| `a100_unlock: handover refused` | 交接被拒（R13，冷启动后再试） |
| `a100_unlock: firmware did not stop` | 固件未静默 → 保留 DMA + `__module_get` 使模块不可卸载（R9） |
| `a100_unlock: stage=handoff ret=` | 交还阶段结果码，配合 `retained=` / `cleanup=` |
| `a100_unlock: already bound, left alone` | nvidia 抢先绑定（R16） |
| `a100_unlock: no targeted card present` | `targets` 为空 |
| `a100_unlock: no supported card at` | device ID 不在 `cards[]`（R15） |
| `a100_unlock: runtime layer ready (…)` | 运行期层 attach |
| `a100_unlock: runtime layer did not attach` / `runtime layer unavailable` | mclk / idle 旋钮禁用（§6） |
| `a100_unlock: resources retained=` | 资源保留决策（R9） |
| `a100_unlock: failure … error=… last_mmio=` | 精确到单条寄存器写（R13） |
| `a100_unlock: stage=cmp-geometry name=` | CMP：该卡选用的 CFG1/LMR 配对（§12a） |
| `a100_unlock: stage=bar1 event=result … covers_fb=` | CMP：BAR1 扩容结果；没有此行时，窗口由固件提供（§12b） |
| `a100_unlock: stage=bar1 event=unavailable` | 固件/桥不提供 resizable BAR，BAR1 保持 BIOS 大小（不是失败） |
| `a100_unlock: stage=link event=ladder-start …` | 梯队开始前的基线读数：`card_fuses=`/`port_fuses=` 是两端各自的速率向量，`lnkctl2=`/`lnkctl3=` 是两端当时的目标速率与均衡请求位。用来判断特权窗口是否仍然有效，以及梯队是从什么状态起步的（§12c） |
| `a100_unlock: stage=link event=ask-refused want= card_lnkctl2= port_lnkctl2=` | 刚写入的目标速率没有留在寄存器里。紧随其后的拒绝行因此不能作为槽位的证据；该寄存器的另一个所有者（端口上通常是 `pcie_bwctrl`）才是待查对象（R21） |
| `a100_unlock: stage=link event=rung-refused target= rung= found= peak_gen= …` | 某一级被拒。`found=` 是本轮起步速率，`peak_gen=` 是整轮里出现过的最高速率：两者相等说明链路从未离开，`peak_gen=` 更高说明动过又被拉回 |
| `a100_unlock: stage=link event=priv-refused` | `XVE_OVERRIDE` 未写入：窗口被驱动收回；需要修改的是放置时机（R21） |
| `a100_unlock: stage=link event=ladder-skipped reason=link-not-exclusive` | 上游口下不止这一个设备，主动放弃（R21） |
| `a100_unlock: stage=link event=trained gen=` / `event=fallback trained=` | 梯队的判定行；`fallback` 的 `trained=` 必须读取（R21） |
| `a100_unlock: stage=link event=ladder-done … ret=` | 运行期层收口行；日志被覆盖后它是仅存的判据 |
| `a100_unlock: stage=link event=no-bridge` | 该卡没有上游端口，链路保持固件训练的结果 |
| `a100_unlock: stage=link event=baseline-trained gen=2` | boot 事务按配方训练了 Gen2 基线。**CMP 每次开机都有这一行**，与是否配置 `pcie_gen` 无关，不能作为梯队执行的证据 |
| `a100_unlock: stage=link event=baseline-refused` / `baseline-skipped` / `baseline-ignored` | 基线未写入：上游口不独占（skipped）、配方的 `boot_gen` 不在 2..4（ignored）、或重训练失败（refused）。此时后续任何链路读数都只能对照固件留下的状态解读 |
| `a100_unlock: stage=link event=config-space-lost` | 重训练中途卡的配置空间不再应答（LnkSta 读回全 1）。不能据此判断哪一级未保持，也不能归因于槽位；断电冷启动后重读 |
| `a100_unlock: stage=bar1 event=result … supported=` | 卡自身的 REBAR 支持位图（位 N = 2^(N+20) 字节）。无更高位=卡的容量上限；有更高位而尺寸未变=桥窗口或 `preserve_config`；`supported=0`=解码器写入未生效 |
