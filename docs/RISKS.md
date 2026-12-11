> 事实来源：源码 + 两轮真机实测（2026-12-03：转成 A100 80GB PCIe 的 CMP 170HX，
> Debian 13 / 6.12.118 / 驱动 615.71.09；2026-12-05：CMP 原生身份 + 64 GiB 几何 +
> `--pcie-gen 4`）。实测记录见
> [VALIDATION.md](VALIDATION.md#实测记录2026-12-03)；本文件里标"未验证"的项才是未测的。

# RISKS — 风险登记册

面向要动这张卡的人。每条给出：**现象 → 影响 → 规避**。
"现象"是能观测到的信号（dmesg 串、sysfs 读数、命令结果）；本仓库**不给出性能量级**
（没有带宽、功耗或算力的数字），所以只写判据。

风险按严重度排列。观测方法见 [VALIDATION.md](VALIDATION.md)，机制见
[ARCHITECTURE.md](ARCHITECTURE.md)、寄存器契约见 [FEATURES.md](FEATURES.md)。
**例外：R17–R21 属宿主侧的配置 CLI（`a100-config`）与 CMP 侧的 PCIe 操作**，按主题排在
最后，严重度仍标在各自标题里；R17–R20 已在目标机上完整执行过一轮（见
[VALIDATION.md §11](VALIDATION.md#11-配置-cli-的验证)），并通过 24 个假根目录里的离线测试。
该轮验证只证明其按设计工作，不证明设计覆盖所有发行版与引导器。
代码注释引用 R10/R16a/R16b/R16c/R21，
所以这里的编号不参与任何排序约定，不要重新编号。

---

## R1 · 真机验证只有一轮（最高）

- **现象**：截至本记录，真机只跑过**一轮**完整流程（转成 A100 80GB PCIe 的 CMP 170HX，
  Debian 13 / 6.12.118 / 驱动 615.71.09）。已验证：开机事务 `unlocked`、FP64/ECC/P2P
  写入到位、显存从 1512 MHz 超到 1728 MHz（PLL 系数 `0x00014001` 回读确认）、
  空闲降频有效并可按需恢复。**未验证**：ECC 的可见性（`nvidia-smi` 仍报 `N/A`，见 R2）、
  长时间高负载稳定性、多卡并发超频、其它内核与驱动组合、以及断电/休眠往返。
- **影响**：任何"应该可以"的推断都不成立；未知的失败模式仍可能出现，最坏情况是卡进入
  需要冷关机的状态。
- **规避**：只在**可牺牲**的机器上跑，并且这台机器上不要跑不能丢的数据——卡本身断电
  就能回到未解锁状态（本模块不写 VBIOS、不写熔丝、不改几何），但显存时钟/ECC 出问题时
  跑在上面的任务和文件系统可能先坏。准备好 `sudo ./packaging/remove.sh` 与
  `targets=` 置空两级退路，以及一次真正的断电。
  按 [VALIDATION.md](VALIDATION.md) 逐阶段推进，任一阶段不通过就停在那里，不要跳步。

## R2 · ECC 已开但不可见：没有可用的错误观测，只能压低出险概率

- **实测（2026-12-03，转换 A100 80GB PCIe）**：`ecc=2` 在转换卡上**成功**。
  `ECC silicon prerequisite met: subrevision=2 min=1` →
  `ECC requested=disabled source=EEN absent` →
  `ECC forced although the board does not ask for it` → `hbm_ecc=1`，
  scrub 跑完 80 GiB（`bytes=0x1400000000`），事务 `ret=0`。
- **但 `nvidia-smi` 永远报 `N/A`**：`gpuDeviceRmSubDeviceInitEcc()` 走
  `NV2080_CTRL_CMD_GPU_QUERY_ECC_STATUS`，该命令对 GA100 是
  `rpcCtrlGpuQueryEccStatus_STUB`，返回 `NOT_SUPPORTED`，于是 `bEccEnabled=FALSE`，
  NVML 把整个 ECC 段（**包括 SRAM 计数器**）全标成 `N/A`。这与 ECC 是否真的在跑无关。
- **根因是 InfoROM 没有 EEN 对象**，不是寄存器写失败。CMP 卡的 InfoROM 是 CMP 的，
  刷 A100 VBIOS 不改它。社区文档对这件事的结论是：
  *"Protection runs with or without it; the graft only restores visibility."*
  —— A100 InfoROM + BIT-registry graft 只影响**可见性**，不影响保护本身。
- **所以 ECC 不是白开的。** 同一份文档明确建议：
  *"Keep ECC on under memory overclock: it catches the silent marginal-cell DED
  that appears above about 93 C with no Xid."* 以及
  *"below about 90 C the stray bit noise is ECC-corrected, and real errors start
  above 93 C regardless of the clock you set."*
  转换卡超频正是最需要 ECC 的场景。
- **影响**：看不到任何 ECC 计数器；出现 CE/UCE 时没有 Xid，也**没有任何别的观测手段**——
  温度不是其中之一（见下条）。你能做的只有让错误更难发生，以及在自己的计算里加校验。
- **规避**：
  1. **超频时保持 `ecc=2`**。为了"干净"而关掉，得到的是"没有保护也没有告警"，
     比开着但没有计数器更糟。
  2. **把 HBM 温度当热风险预防手段，不是错误观测手段。** 这两件事必须分清：
     - 社区文档给的事实是"90 °C 以下杂散位噪声由 ECC 纠正、93 °C 以上出现真实错误，
       且与频率无关"，以及"keep the HBM cool"。**它没有给出用温度监控 ECC 的做法，
       也没公开那两个数字的测量条件。**
     - 本项目据此建议：`nvidia-smi --query-gpu=temperature.memory`，90 °C 警戒，
       93 °C 以上停止超频负载（实测本卡空闲 53–58 °C）。这是**本项目的推论**，
       且边界值不是你这张卡的硬阈值。
     - **温度低不等于数据对。** 它只说明"还没到容易出错的温度"，
       不能告诉你已经发生的单比特/双比特错误，也不能替代结果校验。
  3. 想要 ECC 可见性只能换 A100 InfoROM（外部 SPI 编程器 graft），本模块不涉及。
  4. 确认 ECC 真的开着的办法：`probe` 里 `top.ecc_ctrl` 的 bit6（SIDEBAND_EN）
     与 bit0（MASTER_EN）都为 1，实测值 `0x20000061`。
- **与社区配方逐条对照（实测一致）**：文档给的 DRAM ECC 写入是
  `ECC_CTRL 0x009a0470 |= 0x41`、`+0x1004 |= 0x200`、`+0x33c |= 0x3`、`+0x084 |= 0x1`，
  globals `0x0017e318 |= 1` / `0x0017e21c |= 1`，由 SEC2 requester 执行（两个 global
  是 host-write-masked）。本模块的 boot 日志逐条对上：`0x9a0470 → 0x20000061`（bit0+bit6）、
  `0x9a1004 → 0x203`、`0x9a033c → 0x400033`、`0x9a0084 → 0x1`，两个 global 也都置了 bit0。
  **SIDEBAND_EN 意味着全容量**，不是 inline 的 ~1/16 carve。

## R3 · GSP DVFS 覆盖 NDIV，且不重放

- **现象**：sysfs 里 `mclk_ndiv` 读回仍是你要的值，但 `mclk_mhz` 与实测频率不是。
  运行期层是 20 ms 轮询去**收敛**目标值；GSP/RM 自己的 DVFS 也随时可能重写 `COEFF` 的 NDIV。
  `nvidia-smi -lgc/-lmc`、`nvidia-smi -pm` 切换、驱动重载都会引发 GSP 重设时钟。
- **影响**：NDIV 覆盖会被静默丢失，且模块**不会重放**成"永久锁定"的语义——只在轮询点重新对齐。
  在两个轮询点之间、或卡被判定不满足六道门（D3、MEMORY 位丢失、GSP 未就绪）期间，
  覆盖不生效。看起来"设了没用"。
- **规避**：把 `mclk_mhz` / `status`（不是 `mclk_ndiv`）当唯一事实来源；关掉驱动侧的时钟限制
  （不要同时用 `nvidia-smi -lmc` 之类），避免和驱动抢同一个寄存器；
  改完参数后等一个轮询周期再看 `mclk_mhz`。若两者长期不一致，认定为与 GSP 冲突，
  放弃 NDIV 覆盖而不是继续加压。

## R4 · S3 之后可能拿不到重新解锁窗口

- **现象**：S3 恢复后 `a100_unlock: unlock lost after resume`，
  `status` 里 `resume_lost=1`；或 gate 长期不过
  （`0x118234` 低字节不再是 `0xff`、`0x111240 & 7` 不在 `{3,5}`），结果 mclk/idle 旋钮失效。
- **影响**：代码**不重放**这笔解锁。`PM_POST_SUSPEND` 只把该卡标成 `resume_lost=1` 并打一条
  一次性告警，不写任何寄存器。原因是唤醒时卡已归 nvidia 所有、GSP 由它自己的
  `dev_pm_ops` 恢复，SEC2 窗口在这个电源周期内已经关闭；重放只可能与驱动抢
  BAR0/DMA/WPR2 并得到 `-EBUSY`，还可能干扰驱动的恢复。因此 selectors 与 P2P
  保持掉电后的状态，**只有冷启动能重新应用**。
- **规避**：把 S3 当**不支持**处理：生产环境用关机/重启代替挂起。
  验证阶段必须单独跑 S3 一项（见 VALIDATION 的 S3 节），失败就用
  `echo 1 > /sys/bus/pci/devices/<bdf>/remove` + `rescan`，或重启；
  需要恢复解锁效果时按 R7 走 rebind。

## R5 · 该卡的 DMA 必须对设备直通（`iommu=pt` 是常见手段，不是判据）

- **现象**：卡处于 IOMMU 翻译域时，事务在早期阶段就失败，常见
  `a100_unlock: unlock failed` 配 `stage=dma` / `stage=preos`，或 `firmware did not stop`。
- **影响**：SEC2/Booter 使用物理可见的 DMA 缓冲区；在开启 IOMMU 翻译的路径上地址翻译不在
  验证范围，失败模式不可预测，最坏留卡在半途状态需要 FLR/冷关机。
- **判据是"DMA 直通"，不是"命令行里有 `iommu=pt`"**。两种状态都满足：
  1. 内核命令行带 `iommu=pt`（该卡走 identity 映射）；或
  2. IOMMU 在 BIOS 里关闭，该卡根本不在任何 IOMMU 组里
     （`ls /sys/bus/pci/devices/<bdf>/iommu` 不存在、`ls -d /sys/kernel/iommu_groups/*` 为空、
     `dmesg` 无 `DMAR`/`IVRS`）。实测这台机器属于这一类，命令行因此**没有** `iommu=pt`。
- **规避**：按上面两条之一确认直通，启动后用事实核对，不要只 grep 命令行。
  若环境强制要求翻译模式（例如必需 vfio 隔离），把该卡移出解锁范围
  （`targets=` 不列它），不要指望本模块在这种模式下工作。

## R6 · 固件取自 610.43.03（与目标机驱动版本是两件事）

- **现象**：固件缺失或版本对不上 → `a100_unlock: firmware load failed (%d)`；
  镜像尺寸/签名段校验不匹配（booter `expect`：image 60160、1 个 384 字节签名、
  `os_data_off=34560` 等）→ 事务失败。
- **影响**：整个解锁不发生。booter 镜像和 patch 位置是从 610.43.03 的具体 blob 算出来的，
  换**固件来源**等于换镜像内容，偏移一错就全盘失败（不会"部分生效"，这是好事）。
  注意这里两次提到的是固件来源，不是目标机装的驱动：本模块不读目标机驱动的版本，
  也不校验它，所以"驱动版本对不对"目前**没有任何运行时检查**，
  只能靠你自己记录并在出问题时回看。
- **规避**：`/usr/lib/firmware/a100-unlock/610.43.03/` 下的四个文件
  （`gsp_tu10x.bin`、`gsp_boot_ga100.bin`、`gsp_boot_desc_ga100.bin`、
  `booter_load_ga100.bin`）必须来自 **610.43.03**；不要混用其它版本目录。
  升级 nvidia 驱动版本时，把它当作"需要重新验证整个流程"的事件，而不是"改个目录名"。
  输入缓存在 `~/.cache/a100-unlock/`，离线环境用 `install.sh --offline DIR`。
  （`falcon_loader.bin` 随包但不用，缺它不影响。）

## R7 · PLM 窗口在 A100 VBIOS 上不可读，PLL 门必须运行期重开

- **现象（实测）**：`0x009a3c7c`（顶层 PLL PLM）、`0x009a0148`、`0x009a0168`、
  `0x009a0170`，以及 per-instance 的 `0x900168` / `0x903c7c`，全部读回
  `0xffffffff`；而同一张卡上 `0x903c90` / `0x903c98`（PLL CFG/COEFF）、
  `0x902a0`（refresh）、`0x9a0204`（几何）、`0x9a0470`（ECC）都正常可读。
  boot 事务确实写过这些 PLM 且回读匹配，但 GSP 一接管就失效。
- **影响**：如果按"读不到 PLM 就是没权限"处理，整个时钟层在 A100 VBIOS 上永远
  `-EAGAIN`，`mclk_valid` 恒为 0，profile capture 永远失败。
- **规避**：代码把"读不到"当作"窗口未映射"（只有可读且明确关闭才拒绝），并在**停帧
  缓冲之后**重写一次 `0x9a3c7c` 再写 COEFF。门的有效性由 COEFF 回读兜底：写不进去
  时 `a100_pll_apply()` 读到旧值并回滚，帧缓冲保持停止。诊断用 `tools/ga100_probe`
  看这些地址在当前卡上的真实值，不要凭推断。

## R8 · WPR2 置起后需要冷关机

- **现象**：事务失败进入 `stage=flr` 后仍然不对（例如 `post_wpr2` 读数异常、
  或 `final memory configuration rejected`）；卡看起来"卡住"，GSP 起不来。
- **影响**：WPR（保护范围）类状态不被 warm reboot 清除——这类寄存器需要**完全掉电**才回正。
  带 WPR2 残留继续启动，可能反复失败在同一个阶段。
- **规避**：怀疑 WPR 残留时，关机并**拔电/断电等待数十秒**再上电（cold boot），
  不要只用 `reboot`。这也是首跑必须物理在场（或有可远程控制的 PDU）的原因。

## R9 · DMA 内存保留（`retained`）与模块引用计数

- **现象**：`a100_unlock: resources retained=… firmware_started=1 quiesced=0`，
  且模块无法卸载（`rmmod` 报 in use）。
- **影响**：当固件没有确认静默时，模块**故意**不释放 DMA 页并调用 `__module_get` 增加引用——
  提前释放会让仍在跑的 SEC2/GSP 写进已归还给伙伴系统的页面，造成随机内存损坏。
  代价是这块内存一直被占、模块不能被卸载，只能重启清理。
- **规避**：把 `quiesced=0` 当作硬警告：说明上一次事务留下了仍在运行的固件。
  此时**不要**试图 rmmod、也不要 remove/rescan；直接冷关机（见 R8）后再装回来。
  正常成功路径应看到 `unlocked` 且 retained 不报警。

## R10 · sysfs 读回是"目标值"而不是实测值

- **现象**：`cat mclk_ndiv` 返回你写进去的数，`cat mclk_mhz` 却是另一个数——这不是 bug。
- **影响**：任何以 `mclk_ndiv` 为依据的验证/自动化脚本都会得出虚假的"成功"结论。
  （而且 show 路径**不碰 BAR0**，所以它不可能告诉你硬件的真实状态。）
- **规避**：验证只读 `mclk_mhz` 和 `status`。写脚本时把 `mclk_mhz` 作为断言对象，
  `mclk_ndiv` 仅用于确认参数被接受。`mclk_mhz` 读到 `0` 表示**没有新鲜读数**
  （此刻读不到 PLL，或设备刚脱离可访问状态），不是"频率掉到 0"；
  `status` 里的 `mclk_valid=0` 是同一个信号。

### R10a · `nvidia-smi` 显示的显存频率不跟随 NDIV

- **现象（实测）**：NDIV 已经改成 64（寄存器 `pll_coeff=0x00014001`，模块
  `mclk_mhz=1728`），`nvidia-smi` 仍然报 `1512 MHz`，`clocks.max.memory` 也是 1512。
- **成因**：A100 的显存频率在 RM/NVML 层是一个固定报告值——VBIOS 的 clock table 里
  显存只有一档，RM 的 `Memory Clock Switching Type` 实测为 `Not Supported`。真实时钟
  由 HBM PLL 的 NDIV 决定，NVML 不读它。
- **影响**：用 `nvidia-smi` 判断超频是否生效会得到**错误结论**（以为没生效），
  用 NVML 做监控/限频的框架（vLLM、DCGM、`nvidia-smi -lmc`）也全都看不到这个频率。
- **规避**：判定超频只看两处——`/sys/kernel/a100_unlock/<bdf>/mclk_mhz`
  与寄存器 `0x00900000 + n*0x4000 + 0x3c98` 的 `pll_coeff`。带宽/性能是否真的提升，
  用实际负载测，不要问 `nvidia-smi`。

## R11 · 计数器寄生导致 HBM idle 可能永不生效

- **现象**：卡明明空闲，`status` 却一直显示 busy，日志有
  `a100_unlock: activity counter coverage missing`；idle 降频从不发生，`mclk_mhz` 不下到
  `a100_hbm_idle_ndiv` 对应的频率。
- **影响**：三个 mask bank 必须共同覆盖必需事件 `{0x00380081, 0x00700000, 0x00000007}`。
  模块不自己申请 PMU 计数器，只寄生 RM 已配置的槽位；一旦驱动没配出足够覆盖，
  **永久判 busy**，idle governor 静默失效（保守设计：没有可信活跃度证据就不降频）。
- **规避**：验收时先看有没有那行 coverage 缺失日志——这是"idle 没生效"的第一诊断信号。
  若出现，`a100_hbm_idle_ms` 显式设为 `0` 接受 governor 不工作（它只做 1 s 慢轮询维护），
  不要靠调小 `idle_ms` 去"逼"它。也不要为了凑计数器去改写 `0x10b*` 区段——那是 RM 的资源。

## R12 · 无 VCO 校验，NDIV 只有 30..80 钳位

- **现象**：写入 `a100_mclk_ndiv=80` 被接受，`mclk_mhz` 按 `27 MHz × NDIV / MDIV / PLDIV`
  算出偏高频率；模块不会拒绝、也不会告警"这超出 PLL 的 VCO 可用区间"。
  只有越界值（`<30`、`>80` 且非 0）会被拒并打
  `a100_unlock: ignoring a100_mclk_ndiv=%d, valid values are 30..80 or 0`。
- **影响**：30..80 区间内**没人替你判断锁相环能不能锁**。写高 NDIV 就是超频
  （日志会记 `OVERCLOCK:`），可能造成显存数据错误、卡挂起、需要冷启动恢复，
  而这些都不是模块能预检的。
- **规避**：从 `0`（启动 profile）出发，小步上调，每一步用真实 HBM 带宽/ECC 错误率压测；
  出现任何 CE/UCE 或挂起就退回上一个值并把它视为上限。不要相信"没报错就是安全"。
  写完必须看 `mclk_mhz` 是否落进合理范围，并确认 `LOCK` 位（`0x98bc90` bit5）语义正常。

## R13 · 事务失败 → FLR 的残余风险

- **现象**：`a100_unlock: unlock failed` 配 `stage=flr post_wpr2=… cmd=… chip=…`。
- **影响**：失败路径会 FLR，但 FLR 只重置功能，不重置所有 sticky 的 PLM/WPR 语义；
  若失败发生在 WPR2/PLM 已部分生效之后，warm reboot 未必清理干净（见 R8）。
- **规避**：把首次出现的 `unlock failed` 当分界线——之后的每一次调试都从**冷启动**开始，
  避免在已经半坏的卡状态上继续叠加尝试。
  保留 `a100_unlock: failure %s:%u error=%d … last_mmio=%#x:%#x` 整行用于定位。

## R14 · P2P 回读失败会连累整笔事务

- **现象**：`a100_unlock: P2P secure-option read override failed` 紧跟 `unlock failed`；
  trap 被拆（`0x122678 = 0`）后整笔 `-EIO` → FLR。
- **影响**：P2P 是唯一"host 侧硬校验"的项目，所以在需要 P2P 的机器上，
  一个硬件差异就能让 FP64/ECC 一起拿不到（全有或全无）。
- **规避**：不需要 P2P 时用 `p2p=0` 先把其它功能验通，再单独打开 `p2p=1` 复现与定位。
  成功时对应日志是 `a100_unlock: PCIe P2P mailbox permissions and read override enabled`。

## R15 · 转换卡身份前提不成立

- **现象**：`a100_unlock: no supported card at …` 或 `no targeted card present`；
  或 `lspci -nd ::0302` 看到的身份三个都不沾：`10de:20b5`（A100 80GB PCIe，含刷了
  正品 A100 VBIOS 的 CMP）、`10de:20c2`、`10de:2082`（两个 CMP 170HX SKU）。
- **影响**：卡没刷成 A100 VBIOS、熔丝未改、或 `targets` 写错（分隔符必须是逗号、
  ID 必须是完整 BDF 或 `vendor:device` 十六进制不带 `0x`）时，模块什么都不做。
  两个 CMP 身份**在** `cards[]` 里，走 CMP 配方；但显存几何、链路梯队、BAR1 扩容
  三个开关默认全关，所以在 CMP 上只开 `--preset unlocked` 不会碰任何布局寄存器。
  一张报 `20b5` 的卡上这三个开关会被忽略——自称 A100 的卡没有藏着 FBP 的余地对表可写。
- **规避**：先把枚举身份验对再谈解锁：确认 VBIOS 是 A100 的 92.00.A0.00.03，
  并只把你**亲自验证过**的身份写进 `targets`。想临时停用整个模块，把 `targets=`
  置空即可。

## R16 · 加载顺序/打包配置错误（静默不干活）

- **现象**：dmesg 里完全没有 `a100_unlock: unlocked`，同时 nvidia 已经绑定成功；
  或 `a100_unlock: already bound, left alone`；或 `runtime layer did not attach` /
  `runtime layer unavailable (%d), clock and idle knobs disabled`。
- **影响**：解锁没发生但系统看起来正常——最容易长期被忽略的一类失败：你以为在用 A100 特性，
  其实一直没用。
- **规避**：确认三件事全部成立：(1) `/etc/modprobe.d/a100-unlock.conf` 里的
  `softdep nvidia pre: a100_unlock`；(2) 模块确实在 initramfs 内
  （dracut `force_drivers` / initramfs-tools init-top 脚本 / mkinitcpio 把模块排在
  `MODULES` 里 nvidia 之前），改过 drop-in 后**重建过 initramfs**；(3) `targets` 非空。
  每次安装后都跑一遍 VALIDATION 的"加载顺序"检查项，别只看 `nvidia-smi` 能起来。

### R16a · 模块被安装成 `a100_unlock.ko.xz`，内核拒绝加载

- **现象（实测）**：`dmesg` 里一条 `a100_unlock` 都没有，`lsmod` 也没有；手动
  `insmod a100_unlock.ko.xz` 报 `Invalid parameters`，而同一批字节解压成 `.ko`
  后正常加载。init-top 用的是 `modprobe -q`，失败是静默的，所以整台机器看起来正常。
- **成因**：`dkms install` 走 `make modules_install`，内核若开了
  `CONFIG_MODULE_COMPRESS_XZ` 就会写成 `.ko.xz`。即使内核同时声称
  `CONFIG_MODULE_DECOMPRESS=y`，实际加载仍可能被拒（Debian 6.12.118 实测如此）。
- **影响**：模块从未加载、boot 事务从未执行，但没人会发现——除 GPU 仍带着上一次
  开机留下的易失状态，看起来"解锁还在"。
- **规避**：`packaging/install.sh` 在 `depmod` 之前把安装好的 `.ko.xz` 解压成 `.ko`，
  然后才重建 initramfs，所以安装那一刻是自洽的。
- **但这道修复只覆盖安装脚本跑的那一次。** `dkms.conf` 是 `AUTOINSTALL="yes"`，
  内核升级时 DKMS 会自动重建模块，走的是 `make modules_install`，同一个内核配置下
  会**再次**写出 `.ko.xz`。安装脚本不会在那时运行，所以升级后必须手动补回三步：

  ```sh
  sudo ./packaging/install.sh            # 最简单：重跑一次，它自带 unxz + depmod + initramfs
  # 或者手工三步，顺序不能变：
  sudo unxz -f /lib/modules/$(uname -r)/updates/dkms/a100_unlock.ko.xz
  sudo depmod -a "$(uname -r)"
  sudo update-initramfs -u -k "$(uname -r)"    # 只改硬盘上的 .ko 而不重建 initramfs 是无效的
  ```

  顺序为什么不能反：initramfs 里存的是**那一刻**硬盘上的模块副本。先重建 initramfs
  再解压，开机加载的仍是压缩版，症状和原来一模一样。

  上面三处 `$(uname -r)` 指的是**当前正在运行**的内核。升级内核后请先重启到新内核再执行；
  如果抢在重启前做，要把三处都换成新内核的版本号，否则修好的是旧内核，新内核第一次启动
  仍然是压缩版。

### R16b · `dkms` 说装好了，但模块文件根本不存在

- **现象（实测 2026-12-03）**：`install.sh` 一路跑完、没有报错，`dkms status` 也显示
  `a100-unlock/0.1.0 ... installed`，但 `/lib/modules/$(uname -r)/updates/dkms/` 里
  **没有任何 `a100_unlock` 文件**。重启后模块没加载，`dmesg` 里没有一条 `a100_unlock`，
  整台机器看起来完全正常——和 R16a 一样的症状，但成因不同。
- **成因**：`dkms install` 认为该版本"已经安装"时会打印
  `already installed ... skip` 并**直接返回成功、什么都不复制**。而它的安装记录可以和
  文件系统脱节：跑过一次 `remove.sh` 但清得不彻底，或者手工删过 `/lib/modules` 下的模块，
  记录就会留下来。此后 `install.sh` 里的 `unxz` 因为找不到 `.ko.xz` 被 `[ -f ]` 静默跳过，
  `depmod` 正常，initramfs 照常重建（只是不含模块），最后打印"安装完成"。
- **影响**：解锁从未发生。这比 R16a 更隐蔽，因为 `dkms status` 还会主动告诉你"已安装"。
- **规避**：`install.sh` 现在会在 `dkms install` 之后**核对文件是否存在**，不存在就用
  `--force` 重试一次，仍然不存在就以非零退出并说明是 dkms 记录与文件系统脱节。
  手工核对与修复：

  ```sh
  ls -l /lib/modules/$(uname -r)/updates/dkms/ | grep a100_unlock   # 必须能看到 .ko
  sudo dkms remove a100-unlock/0.1.0 --all        # 清掉漂移的记录
  sudo dkms install --force -m a100-unlock -v 0.1.0 -k "$(uname -r)"
  # 之后仍然要走 R16a 的三步：unxz → depmod → update-initramfs
  ```

  一句话判据：**`dkms status` 说 installed 不算数，`ls` 能看到 `.ko` 才算。**
- **判定方法**：`lsmod | grep a100_unlock` 有输出，且 `dmesg | grep 'a100_unlock: unlocked'` 有记录。

### R16c · 平台不给 BAR0，boot 事务开局就 -22（init-top 的预载契约）

- **现象**：`unlock_transaction_claim:... error=-22 ... bars=0x0,0x0,... bar=0`，
  紧跟 `unlock failed (-22)`；而卡本身没问题——几秒后重新排布桥窗口的组件把 BAR 0
  分配上了，nvidia 正常绑定到一张**从未解锁**的卡。
- **成因**：某些平台（尤其带 ReBAR/桥窗口重排 shim 的）在 initramfs 早期还没有
  BAR0，boot 事务连寄存器窗口都拿不到。这不是卡的问题，是**顺序**问题，所以修复
  在 init-top 脚本里，不在模块里。
- **本模块的做法**：`packaging/boot/initramfs-tools-init-top` 在自己的 `modprobe`
  之前先预载一个 shim（默认 `cmp_rebar_shim`），并在预载成功时做一次**有上限的
  BAR0 等待**（上限 5 s；没有预载任何 shim 的机器一秒都不等）。
- **这个开关不在模块参数里**：它用的是裸 token `a100_preload=<a,b>`，
  `a100_preload=none` 关闭。之所以不是 `a100_unlock.preload=`，是因为模块会为
  不认识的 `a100_unlock.*` 打一条 unknown parameter，而那条日志在本仓库的口径里
  等于"模块版本与文档不符"（R16/R16a/R16b 都靠它排障），不该被一个宿主侧开关触发。
- **代价与判读**：`a100-config` 只管 `a100_unlock.*`，所以这个 token 既不被
  `apply` 记录、也不被 `verify` 检查。要确认 shim 有没有跑，看
  `dmesg | grep -i 'rebar\|repack'` 与 init-top 自己的输出，不要从本模块的日志推断。

---

以下四条是**宿主侧配置 CLI**（`/usr/sbin/a100-config` +
`/usr/share/a100-unlock/lib/a100-common.sh`）带来的风险。它们不改卡、不写寄存器，
改的是这台机器的引导配置和使用习惯，所以按主题排在严重度序列之后。
命令语义见 [CONFIG.md](CONFIG.md)，验收见
[VALIDATION.md §11](VALIDATION.md#11-配置-cli-的验证)。
这四条已在目标机上完整执行过一轮（安装 → `doctor` → `set` → `apply` → 断电 →
`verify`/`status`，输出记录在 [VALIDATION.md §11](VALIDATION.md#11-配置-cli-的验证)），
并通过 24 个假根目录里的离线测试。未覆盖的部分是真实 `update-grub` 的产物、真实 sysfs
权限、以及非 GRUB 的引导器；`verify` 的链路判读分支随那次 Gen4 启动一起走过，
对 BAR1 的判读（R21）目前只有离线测试依据。

## R17 · `apply` 会自动修改引导器（高）

- **现象**：`sudo a100-config apply` 修改 `/etc/default/grub` 的 `GRUB_CMDLINE_LINUX`，
  然后执行 `update-grub` 重新生成 `/boot/grub/grub.cfg`。写坏这个文件，最坏结果是
  **下一次无法启动**。
- **影响**：这是本工具里唯一能让人**开不了机**的操作，而且它影响的不是那张卡而是整台机器
  ——引导器上还有别的发行版、别的内核、`iommu`/`nomodeset` 之类别人的参数。
  更要紧的是：**目标机没有串口**。图形界面进不去还能靠 SSH 猜，引导器坏了则连 SSH 都没有，
  最坏情况要**人到机器旁边**（外接键盘、GRUB 命令行、恢复介质或 `grub-reboot` 单次引导）
  才能救回来。这是本清单里唯一一条"远程救不回来"的风险。
- **缓解**（`apply` 的既有机制，按发生顺序；细节在 CONFIG.md §4）：
  1. **只对已验证过的后端代劳**：必须同时有 `/etc/default/grub` 和 `update-grub`，
     且**没有** `grub2-mkconfig`、**没有** systemd-boot 条目。任何一条不满足就拒绝执行、
     退出非零、列出探测到什么，然后打印手工做法。猜引导器正是让机器变砖的方式。
  2. **写之前要批准**：先给 before/after 的 diff 和将被剔除的 token，再念一遍备份路径与
     将执行的命令，然后问 `写错会导致下次无法启动。确认执行？[y/N]`。
     `--yes` 跳过提问；**stdin 不是终端又没有 `--yes` 时它拒绝执行**
     （`not a terminal; pass --yes`）而不是挂在那里等一个没人回答的提示。
     `--dry-run` 停在提问之前，一个字节都不写。
  3. **写前备份**：`/var/backups/a100-unlock/grub.<UTC 时间戳>`，撞名加后缀、
     **永不覆盖旧备份**；备份失败就直接退出，不在没有备份的前提下动引导器。
  4. **原子写**：临时文件 + 恢复原权限原属主 + `mv -f`。半写的 `/etc/default/grub`
     就是一台开不了机的机器。
  5. **写后从生成物回读校验**：核对的是 `/boot/grub/grub.cfg`（真正决定能否启动的东西），
     不是它自己刚写的 `/etc/default/grub`。要求的参数缺失或值不对 →
     恢复备份、**再跑一次 `update-grub`**（从恢复后的源文件重新生成，否则留下
     一个和源文件不一致的引导配置，正是这条路径唯一还能变砖的方式）、非零退出。
  6. 写坏时它自己就是第一个发现者，而不是等到下次开机。
- **剩余风险（没被上面任何一条覆盖）**：
  - `update-grub` **自身**失败（磁盘满、`/boot` 只读、grub 配置里有别的语法错误）时，
    工具恢复备份并再跑一次生成器；如果第二次仍失败，它只留下"源文件已恢复，但引导配置
    可能与之不一致，请手工重跑 `update-grub`"这样的警告。**此时必须人工确认引导器状态再重启**
    ——不要相信"脚本报了警告所以应该没事"。
  - 备份目录不会被自动清理，而**本 CLI 没有 `rollback` 子命令**：恢复备份得你自己
    `cp` 回去再 `update-grub`。真到那一步，先 `--dry-run` 看清将要恢复成什么。
  - `apply` 只维护 `GRUB_CMDLINE_LINUX`。别的东西改了这个变量（发行版的升级工具、
    镜像构建流程、别人的手工编辑）会与之互相覆盖。
  - 首次在一台机器上跑 `apply` 之前：确认这台机器有**带外退路**（可控 PDU、恢复介质、
    或者人在旁边）。没有的话先用 `--dry-run`，把实际写入留给有人在场的时候。
- **判定方法**：`sudo a100-config apply --dry-run` 看 diff；真实 apply 之后
  `ls -lt /var/backups/a100-unlock/` 有当次备份，`grep 'a100_unlock\.' /boot/grub/grub.cfg`
  与 `sudo a100-config status` 一致。

## R18 · `/etc/default/grub` 的所有权模型：手写的内容会被覆盖（中）

- **现象**：手工往 `/etc/default/grub` 的 `GRUB_CMDLINE_LINUX` 里写
  `a100_unlock.sm_reconfig=0` 之类的参数，跑过一次 `sudo a100-config apply`
  之后**它们不见了**。
- **影响**：**这是设计，不是缺陷**，但你必须先知道它的规则：
  **凡是以 `a100_unlock.` 开头的 token 都归本工具所有**（前缀就是所有权标记，
  没有 BEGIN/END 注释块，也没有独立段落）。`apply` 每次都以
  `/etc/default/a100-unlock` 为准重建这一串 token：配置文件里没要求的**全部剔除**，
  其余 token 原样保留、顺序不变。也就是说
  **"我在 grub 里手工加过参数"这件事不会存活到下一次 `apply`**。
  反过来，这正是修掉一类事故的手段：以前有人在 `/etc/default/grub` 里手写
  `a100_unlock.sm_reconfig=0` 做实验，测完忘了删，之后每次开机都带着它，
  没人看得出来——现在它会被自动剔除。
- **规避**：想让某个参数存在就用 `a100-config set`，想让它消失就用 `unset`
  然后 `apply`；不要绕过配置文件直接写引导器。
  如果确实需要在引导器里长期手工放 `a100_unlock.*` 做调试：**不要放**属于本工具管辖的
  那八个参数名。回读校验拿生成物 `/boot/grub/grub.cfg` 和配置文件比对，
  "没有被配置要求、却出现在生成物里"的**已知参数名**算校验不通过，会触发恢复备份并
  重新生成（即与该工具反复冲突，且每次 `apply` 以失败结束）。
  只有它**不认识**的 `a100_unlock.<别的名字>` token 才是"只警告、不与之争抢"
  ——那条留给的是 `/etc/grub.d/40_custom` 中第三方写入的内容，不是本项目的调试开关。
  调试的正确方式仍然是修改配置文件（或 `set`）+ `apply`，结束后 `unset` + `apply`。
  此外，`status` 会在表格之前提示"还留在 `GRUB_CMDLINE_LINUX_DEFAULT` 中的本项目 token"
  ——那是 `apply` 会删除的内容，出现该警告说明存在手工写入。
  配置文件本身（`/etc/default/a100-unlock`）**允许**手工编辑，但会被严格校验：
  未知键、非法值、非 `KEY=value` 的行，任何读取它的命令都带行号报错退出。
  这不是不便，而是设计目的：**拼写错误的键不可能进入引导器**。

## R19 · 冷启动参数的 sysfs 变成只读，写入不再"看起来成功"（中）

- **现象**：`echo 1 > /sys/module/a100_unlock/parameters/fma`
  报 **`Permission denied`**（`sm_reconfig`、`ecc`、`p2p` 同样）。
- **成因**：这些冷启动参数的 `module_param` 权限从可写改成 **`0444`**；
  `targets` 本来就是 `0444`（这次给它补了描述）。CMP 那五个
  （`cmp170hx_geometry`、`cmp170hx_cfg1`、`cmp170hx_range`、`pcie_gen`、`bar1`）从一开始就是
  `0444`，加起来一共 10 个只读。运行期那三个
  （`a100_mclk_ndiv`、`a100_hbm_idle_ms`、`a100_hbm_idle_ndiv`）仍是 `0644`，照常可写。
- **影响**：任何靠 `echo ... > /sys/module/a100_unlock/parameters/<冷启动键>`
  来调参数的脚本或习惯都会突然失效。
- **为什么这是故意的**：改之前那条写入会**成功返回**——内核把值存进变量、
  命令退出码 0、没有任何报错，但效果要等下一次重启才会出现（这四个参数只在模块
  init 时被读一次）。"看起来生效了其实没有"是**更坏的失败模式**：它会让人以为
  实验已经做了。现在它立刻拒绝，并且拒绝本身就是提示。
- **规避**：冷启动参数走 `sudo a100-config set --fma on` → `apply` →
  **一次完整断电重启**（见 CONFIG.md §3 的三层生效语义、R10/R8 关于热重启的说明）。
  运行期参数仍然可以直接写 sysfs，也可以用 `a100-config set`（它同时写入配置文件，
  加 `--once` 则只写 sysfs，不写入配置文件）。
  把依赖 `echo` 的旧脚本改掉——**先 `a100-config status` 看真实状态，再决定动什么**。
- **判定方法**：`ls -l /sys/module/a100_unlock/parameters/` 应是 5 个 `-r--r--r--`
  加 3 个 `-rw-r--r--`（`modinfo -p` 不显示权限位，别拿它核权限）。

## R20 · 配置漂移：文件里是这样，机器上不是（中）

- **现象**：改了 `/etc/default/a100-unlock`（手工编辑或 `set`）却没跑 `apply`；
  或者 `apply` 成功了却没重启。结果配置文件、引导器、本次启动的 `/proc/cmdline`
  **三者不一致**，而每一处单独看都"正常"。
- **影响**：这是 CLI 模式下新的静默失败类别，和 R16 一类：你以为在用某个配置，
  其实机器带着另一个配置在跑。三层是明确分开的——
  ① 配置文件只是**你的意图**，没有任何东西读它；② `apply` 把它推入引导器，
  要**重启**才进内核命令行；③ 模块在 init 时读一次，冷启动键到此为止。
  另一个变体：`/etc/modprobe.d/a100-unlock.conf` 里那行 `options a100_unlock targets=…`
  是**另一条独立通道**，和本工具的参数**叠加**，最终值取决于内核解析顺序。
- **规避**：
  1. 用 `sudo a100-config status` 做核对——它把**配置值 / 本次启动 / 硬件读回**并排显示，
     状态列直接给出结论：`⚠ 配置已改，未 apply`、`⚠ 已 apply，待重启`、
     `⚠ 本次启动带参数，配置里没有`、`⚠ 运行期值(x)与配置(y)不一致`、
     `⚠ 模块未加载，待下次启动`。读不到的字段打 `—`，绝不编一个数
     （SM-RECONFIG 那行永远是 `—`，因为没有寄存器回读路径）。
  2. 开机后跑 `sudo a100-config verify`：它判的是"这次开机到底发生了没有"，
     把**冷启动键**的配置/本次启动不一致直接判为失败（运行期键不一致只警告，
     因为它们本来就不靠重启生效）。
  3. 每次改完参数固定跑 `status`，不要靠"我记得我 apply 过了"。
  4. `apply` 成功后它会主动告诉你本次启动还看不到这些参数、需要一次**完整断电**重启，
     并让你跑 `verify`——那一步不能省。
  5. `remove.sh` 会顺手把引导器里的 `a100_unlock.*` 全部剥离（见 VALIDATION §10），
     所以卸载不会留下漂移的参数。
- **判定方法**：`sudo a100-config status` 所有行都是 `✓` 或 `✓ 默认`；
  `cat /proc/cmdline` 与 `grep 'a100_unlock\.' /boot/grub/grub.cfg` 两边一致。
- **诚实的限制**：以上全部**依赖有人去运行它**。CLI 不会后台检查、不会自己提醒，
  这一版**也没有 systemd 集成**（没有服务、没有 timer、没有开机自动 verify）。
  把"每次开机后跑一次 `verify`"写进你自己的流程或开机脚本里，否则漂移只会等到
  某次调试时才被发现。

## R21 · 链路梯队与 BAR1 扩容：重训练造成总线中断窗口；BAR1 resize 仍未在真机执行（高）

适用于 `pcie_gen=3|4`、`bar1=on`，以及 **CMP 上那次无条件的 Gen2 基线重训练**
（配方的 `relink`+`boot_gen=2` 不受这两个开关控制，所以两个都关闭时 boot 事务仍会
把链路重训练到 Gen2——中断窗口与“桥的配置空间被本模块做过 read-modify-write”这两条
一样适用）。两者都只作用在 CMP 配方上（`10de:20b5` 的 A100 配方要求的是 0），默认全关。

- **现象（一次中断窗口）**：梯队运行期间该链路上没有任何流量。`stage=link event=walk`
  （或没有 E1 时的 `event=phase-a`）到 `event=trained`/`event=fallback` 之间的时间窗，正常
  远低于 1 s，最坏约三十秒（每一档的轮询次数有上限，最多四轮梯队，每轮另加一次 strap 锁存
  等待与两次 E1 settle，外加收口的那一次 settle）。这个上限是**内核节拍**的函数而不是常数：
  `msleep()` 向上取整到 tick，HZ=100 的内核会把每一次 10 ms 轮询睡成两个 tick，整段随之翻倍。
  这段时间内挂在**同一条链路**上的任何设备都看不到设备：不是变慢，是完全不可见。
- **影响**：
  1. 如果上游口下面不止这张卡（例如 switch 下游口后面还挂了一块 NVMe 或另一张卡），
     中断窗口会落在其他设备的 DMA 上。`link_guard()` 因此**主动放弃**并打
     `stage=link event=ladder-skipped reason=link-not-exclusive siblings=N`；
     这不是失败，但需要记录没有 Gen4 的原因。
  2. 上游桥的 `LNKCTL2`/`LNKCTL`/`LNKCTL3` 是读-改-写，而这段只持有**显卡**的 device lock，
     没有 `pci_cfg_access_lock(bridge)`（内核自己的重训练路径会获取）。代价不是崩溃，
     而是与并发访问桥配置空间的路径（hotplug、AER）做读-改-写时可能**丢失对方的写入**。
     这与参考实现（cmpunlocker 的 RM 锁只覆盖 GPU、从不覆盖桥）等价，属于**有意偏离内核惯例**，
     在此记录而不留给后人重新发现。
  3. **失败的梯队可能是降级而不是无操作**。`fallback` 会把链路停在“实测达到的最高一档”，
     从未离开 Gen2 才回 Gen2。如果 BIOS 或驱动本来把这条链路带到了 Gen3，而 phase-A
     打断后未能恢复，结果比不执行低一档。`event=fallback … trained=genN` 是这个比较的
     唯一证据，验收时必须读取这个 `trained=`，不能只看系统是否崩溃。
  4. 一次驱动初始化**只执行一次**，之后 RM、BIOS 或 hotplug 把链路拉回 Gen2 也不会重走
     （`link_walk=1` 而 `link_gen=2` 就是这个状态）。这是设计：在活流量上执行第二次重训练，
     是用一个确定的停顿替换一个不确定的停顿。**掉卡不重走梯队**——掉卡意味着链路、供电或
     固件处于未被刻画的状态，在此基础上再次重训练是在已有故障之上叠加新的变量。处置是断电冷启动。
- **BAR1 扩容另有一条**：`gu_pcie_bar1_resize()` 成功后调用
  `pci_assign_unassigned_bus_resources(pdev->bus)`，那会**重排整条二级总线**的资源，
  所以它只在 boot 事务（驱动尚未绑定）中合法。在交换板子上“任何东西”都包括这张卡同一
  总线上的其他设备。**该路径至今没有在真机上执行过**：已实测的那台机器 BAR1 窗口由固件
  预先开启，模块自己的 resize 一步都没有执行。**如果平台已经提供足够大的 BAR1，就保持
  `bar1=off`**——为已经足够的窗口承担一次未经实测的重排，没有收益。
- **前提条件（已实测）**：梯队依赖 XVE 特权窗口在 nvidia 驱动 init 之后**仍然开启**。
  它一旦被 RM 收回，梯队的全部 PHY 侧写都会作废，`event=priv-refused wrote=… readback=…`
  是这件事的唯一证据；此时要修改的是梯队的**放置时机**，与槽位、线缆或 BIOS 无关。
- **桥的 `LNKCTL2` 在多数机器上另有所有者**。内核的 `pcie_bwctrl` 会绑定在支持链路带宽
  通知的下行口上，而它是内核里唯一写该口目标速率的驱动；本模块直接读-改-写同一个字，
  两者之间没有协调（实测见过端口该字被写成目标速率范围 1..6 之外的值）。
  **后果不是崩溃而是判读失效**：速率变化只在两端都要求该速率时才可能发生，所以“置
  Retrain Link 时端口是否正在要求 gen N”若没有读数，紧随其后的拒绝行既可能被读成
  “槽位拒绝”，也可能只是端口的要求被别人改走了。`event=ask-refused` 就是为这条风险加的
  读数，它只回答“刚写的值还在不在”。
- **规避**：
  1. 首轮只对**一张**卡开启 `pcie_gen=4`，其余卡留在 Gen2 作为对照组；
     `--pcie-gen` 只能收窄配方要求的那一档，所以同一次启动中 A100 与 CMP 混跑是安全的。
  2. 先看日志再看带宽：`sudo dmesg | grep 'stage=link'`。带宽 A/B 是“运行在 Gen4”的证据，
     此前的所有读回只证明“配置成功并被读回”（R8/R10 的区分在这里同样成立）。
  3. 端到端可能不止一跳。挂在 switch 后面的卡，本模块只训练“switch 下游口 ↔ 卡”这一跳，
     其上还有独立的链路。`trained gen=4` 而带宽没有提升，正确结论是“路径受限”，
     不是“Gen4 无效”。
- **判定方法**：`a100-config verify` 按卡逐条报告 `stage=link`/`stage=bar1` 事件并给出原因；
  `status` 中 `link_ask=`（是否要求过）、`link_walk=`（本次驱动初始化是否执行过梯队）、
  `link_gen=`（卡的 `LnkSta` 当前值）、`bar1_mib=`（内核实际分配到的窗口）四个字段各自独立。
  异常回退：`sudo a100-config set --pcie-gen default --bar1 default` → `apply` → 断电冷启动。
  这些全是易失寄存器，无需擦除任何持久状态。
