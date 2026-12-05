# a100-unlock-lite

给**已经刷成 A100 的 CMP 170HX**（GA100，`10de:20b5`）使用的 Linux 内核模块。
它不修改 NVIDIA 驱动，而是在驱动接管显卡之前执行一次寄存器事务，启用转换过程未启用的
几项能力：

| 能力 | 开关 |
|---|---|
| FP64 / SM 满速 | `fma` |
| 额外 4 个 SM 单元 | `sm_reconfig` |
| PCIe P2P | `p2p` |
| 显存 ECC | `ecc` |
| 显存频率可调 | `a100_mclk_ndiv` + sysfs |
| HBM 空闲降频 | `a100_hbm_idle_ms` / `a100_hbm_idle_ndiv`（默认关闭） |

FP64、P2P、ECC 在开机时那一次事务中写入；显存频率和空闲降频在驱动绑定之后由同一模块
管理。

English: [`README.md`](README.md).

## 验证状态

实测环境：转成 A100 80GB PCIe 的 CMP 170HX，Debian 13，内核 6.12.118，驱动 615.71.09。
另一台机器以 CMP 原生身份（`10de:20c2`）挂在 PCIe switch 后面、与两张真 A100 混跑，
验证了 CMP 的三个开关：驱动正常接受 64 GiB 几何配对，`--pcie-gen 4` 以
`event=trained gen=4` 结束且 `link_gen=4`（寄存器回读；未做带宽测量）。

- 开机事务成功并输出 `unlocked`；FP64、P2P、ECC 的配置写入完成且回读匹配。
- 显存频率从 1512 MHz 提升至 **1728 MHz**（NDIV 64），PLL 系数 `0x00014001` 已回读确认。
- `sm_reconfig` 开启时，CUDA 报告 **122 个 SM**。该数值高于 A100 80GB PCIe 规格表中的
  108，低于完整 GA100 的 128：转换卡的熔丝确定了自身基线，该开关在其基础上增加最后
  4 个单元。
- **FP64、P2P、ECC 的驱动侧行为没有观测证据。** 配置成功、回读匹配与“应用程序中可用”
  是两件事，依赖它们之前先看 [`docs/VALIDATION.md`](docs/VALIDATION.md)。

两个容易被误读的读数：

- `nvidia-smi` **不会**显示超频后的显存频率。A100 的显存频率字段是 RM 的固定报告值
  （恒为 1512）。实际频率读取 `/sys/kernel/a100_unlock/<bdf>/mclk_mhz`。
- `nvidia-smi` 中 ECC 始终报告 `N/A`。ECC 处于启用状态（`hbm_ecc=1`，80 GiB scrub 已
  完成），但该卡的 InfoROM 中没有 A100 的 EEN 对象，驱动的 ECC 查询对 GA100 直接返回
  `NOT_SUPPORTED`。**仍保持 `ecc=2`**：保护是否生效与计数器是否可见无关。

## 显卡前提

1. **身份属于模块支持的两类之一**：`lspci -nd ::0302` 报告 `10de:20b5`（熔丝已修改并刷入
   正品 A100 VBIOS 92.00.A0.00.03），或两个 CMP 170HX 身份之一：`10de:20c2` /
   `10de:2082`。其余身份模块输出 `no supported card`
   并且不做任何操作。CMP 的显存布局、链路梯队、BAR1 扩容是三个**相互独立、默认关闭**
   的开关（`--cmp-geometry`、`--pcie-gen`、`--bar1`）；在 `10de:20b5` 上它们被忽略——
   报告为 A100 的卡没有未列出的 FBP 配对可供选择。
2. **关闭 Secure Boot**，或由使用者自行对模块签名。
3. **该卡的 DMA 对设备直通。** 常见做法是在命令行添加 `iommu=pt`；如果 BIOS 已关闭
   IOMMU 且卡不在任何 IOMMU 组中，则不需要该参数。判据是“DMA 直通”，不是命令行中是否
   存在该参数，见 [`docs/RISKS.md`](docs/RISKS.md) R5。
4. 目标机具备当前内核的 build tree 与 `dkms`。

## 安装

在目标机上，从仓库根目录执行：

```sh
./packaging/install.sh --dry-run    # 打印计划执行的操作，不写入系统
sudo ./packaging/install.sh         # 编译 + dkms + 固件 + initramfs + CLI
```

安装脚本从不修改引导器配置，也不加载或卸载驱动，因此在使用者重启之前，显卡状态不变。

## 启用功能

```sh
sudo a100-config set --preset unlocked --targets detect   # 记录需要启用的功能
sudo a100-config apply                                    # 先显示 diff，再确认
# 完整断电重启（不是 reboot），然后：
sudo a100-config verify
```

三层各司其职：`set` 只写配置文件，`apply` 只写引导器，冷启动才真正生效。命令退出码为 0
不代表显卡状态改变。

`--preset unlocked` = `fma=on sm_reconfig=on p2p=on ecc=2`。显存频率与空闲降频**不在**
preset 中，需显式指定。

`apply` 只写入它能够回退的一种后端——`/etc/default/grub` + `update-grub`：写入前备份，
写入后从生成文件回读校验，不一致时自动恢复。systemd-boot 或 `grub2-mkconfig` 的环境一律
拒绝，并打印手工修改方式。完整命令参考见 [`docs/CONFIG.md`](docs/CONFIG.md)。

### `set` 的选项

| 选项 | 取值 | 设置内容 |
|---|---|---|
| `--preset unlocked` | — | 一次设置四个冷启动开关：`fma=on sm_reconfig=on p2p=on ecc=force`。不包含显存频率、空闲降频，也不包含 CMP 的五个开关：这些选项改变显卡的解码范围，需显式指定 |
| `--targets detect` | — | 用 `lspci -Dn` 扫描 `10de:20b5` / `20c2` / `2082`，写入完整 BDF |
| `--targets clear` | — | 不指定任何显卡；模块即使加载也不产生作用 |
| `--target <bdf\|vendor:device>` | 可重复 | 指定一张卡；每出现一次即替换整个列表 |
| `--fma` | `on` `off` `default` | FP64 与 SM 满速 |
| `--sm-reconfig` | `on` `off` `default` | 额外 4 个 SM 单元 |
| `--p2p` | `on` `off` `default` | PCIe P2P |
| `--ecc` | `off` `auto` `force` `default` | HBM ECC。`auto` = `ecc=1`（板卡要求时写入），`force` = `ecc=2`——转换卡需要该值 |
| `--mclk <MHz>` | `default` | 显存频率；MHz 换算为 NDIV（`27 × NDIV`） |
| `--hbm-idle <ms>` | `default` | 空闲多久后降频，`0` = 关闭 |
| `--hbm-idle-ndiv <n>` | `default` | 空闲状态使用的 NDIV |
| `--cmp-geometry` | `auto` `off` `40` `64` `80` `default` | 仅 CMP：显卡解码哪套显存布局。`auto` 从该卡自身的 CFG1/LMR 选择配对 |
| `--cmp-cfg1` / `--cmp-range` | `<hex>` `default` | 仅 CMP，专家选项：直接指定这两个解码寄存器，不使用实测配对 |
| `--pcie-gen` | `0` `2` `3` `4` `default` | 仅 CMP：链路梯队请求的代次。`0`（默认）表示链路保持 boot 事务训练出的结果 |
| `--bar1` | `on` `off` `default` | 仅 CMP：将 BAR1 扩展至可覆盖显存。固件已提供足够大的窗口时保持关闭 |
| `--once` | — | 与三个运行期选项同用：只写入 sysfs，不写入配置文件 |
| `--dry-run` | — | 只打印计划执行的操作，既不写文件也不写 sysfs |

取值 `default` 等价于删除该键，即“跟随模块默认值”。其余命令：`status`（配置 /
本次启动 / 硬件回读并排显示）、`unset <KEY>...`、`verify`（开机自检）、`doctor`（安装
诊断）、`help`、`version`。

常见用法：

```sh
# 两张卡全部解锁，不超频
sudo a100-config set --preset unlocked --targets detect
sudo a100-config apply          # 然后断电重启，再执行 verify

# 仅本次启动使用 1728 MHz，不写入配置文件
sudo a100-config set --mclk 1728 --once
cat /sys/kernel/a100_unlock/0000:41:00.0/mclk_mhz

# 停用解锁，但保留全部安装内容
sudo a100-config set --targets clear && sudo a100-config apply
```

**安装后默认不执行任何操作**：`targets` 为空时模块在读取 PCI 之前返回，不请求固件、不
访问寄存器。功能生效需要指定显卡。

## 风险简述

- 不要在这台机器上运行不可容忍失败的任务。**断电即可使显卡回到未解锁状态**（本模块不写
  VBIOS、不写熔丝、不修改显存几何），但显存时钟或 ECC 异常时，其上的任务与文件系统可能
  先受损，这部分无法通过断电恢复。
- 必须具备物理断电条件。显卡若停留在异常状态，`reboot` 不足以恢复。
- 最坏情况不是某项功能未启用，而是显存控制器停止工作、只能通过断电恢复。

开始之前先阅读 [`docs/RISKS.md`](docs/RISKS.md)，并按
[`docs/VALIDATION.md`](docs/VALIDATION.md) 分阶段推进，任何一步不通过即停止在该阶段。

## 卸载

```sh
sudo ./packaging/remove.sh
```

移除 dkms 模块、固件、modprobe 与 initramfs drop-in、CLI 及其配置，并从引导器配置中剥离
全部 `a100_unlock.*` 后重新生成。`--keep-config` 保留配置文件。**卸载后冷启动**，
使寄存器状态随断电清除。

只需临时停用：`sudo a100-config set --targets clear`，再 `apply`，再冷启动。

## 范围之外

不写任何熔丝、不修改 InfoROM；不加载、不卸载、不修改 NVIDIA 驱动，也不替换用户态组件。
唯一发生的引导器写入，是使用者执行 `a100-config apply` 的那一次。

凡改变显卡解码范围的选项都必须显式指定，默认全部关闭：`--cmp-geometry`（CMP 的显存
布局）、`--pcie-gen`（链路梯队：先重放配方的 PHY strap 表，再重放均衡块，然后走 Gen3、
Gen4；运行于运行期层，即驱动自身的 PCIe init **之后**）、`--bar1`（通过内核资源路径扩容
BAR1）。报告为 A100（`10de:20b5`）的卡上这三项一律不生效；写入的也均为易失寄存器，
断电后显卡回到 VBIOS 与固件描述的状态。几何配对与链路梯队都已在真机上观测到：
`event=trained gen=4` 且 `link_gen=4`，64 GiB 配对被驱动正常接受。这些是寄存器回读，
只有带宽测量能证明流量跑在那个速率上。BAR1 扩容至今没有在真机上执行过，因此平台已提供
足够大窗口时应**保持 `bar1=off`**（见 [docs/RISKS.md R21](docs/RISKS.md)）。

## 与其他项目的关系

完成一张 170HX 的解锁，流程比本模块长得多：读取显卡、按卡推导方案、打开熔丝门、
以易失方式验证，之后才决定是否真正烧写。**本模块实现的是不烧写的一支**——每次开机重放
一次易失覆盖，也就是社区指南中明确列出的可逆停止点。

以下项目都不是使用本模块的前提，也与本项目没有隶属关系。

| 项目 | 说明 |
|---|---|
| [Allspark：CMP 170HX → A100 解锁指南](https://cmp.wiki/wiki/Allspark:_CMP_170HX_to_A100_unlock_guide)（cmp.wiki） | 整条流程的社区总纲——熔丝 dump、按卡方案、开门、易失验证、烧写、刷 A100 VBIOS。本模块在开机时实现的寄存器级结论，论证均在此处。 |
| [nvflashk-linux](https://github.com/y0usaf/nvflashk-linux) | 可审计的补丁器，使自备的 Linux 版 NVFlash 接受不匹配的 VBIOS——先有这一步，170HX 才会报告为 A100。 |
| [cmp170hx-ffcalc](https://github.com/sayhellotojungle/cmp170hx-ffcalc) | 计算并交叉核验一张卡的 FF 解锁数据，评估其熔丝仍可提供的容量（显存 / SM / PCIe）。它会**烧写熔丝**，不可逆，本项目明确不覆盖。 |
| [esp32-ga100vfi](https://github.com/sayhellotojungle/esp32-ga100vfi) | 使用 ESP32-S3 电压毛刺打开该熔丝门，适用于其他方式无法打开的显卡。结果相同，采用硬件路径，同样烧写熔丝。 |
| [gpu-unlock](https://github.com/Zagitta/gpu-unlock) | Zagitta 的 GeForce 20/30/40 张量吞吐解锁模块。本仓库派生自其 3.0.0-beta，共用 V67/PLM 与驱动加载前时序这套方法。 |

## 进一步文档

- [`AGENTS.md`](AGENTS.md) — 面向 AI agent 的部署指南：检查项、决策点、故障排查
- [`docs/CONFIG.md`](docs/CONFIG.md) — `a100-config` 的每个命令、配置格式、apply 的安全机制
- [`docs/FEATURES.md`](docs/FEATURES.md) — 每项功能写入哪些寄存器、原因
- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — 两层结构、事务阶段、运行期门控
- [`docs/RISKS.md`](docs/RISKS.md) — 风险登记册，开始前必读
- [`docs/BUILD-ON-TARGET.md`](docs/BUILD-ON-TARGET.md) — 编译、固件提取、目标机部署细节
- [`firmware/NOTICE.md`](firmware/NOTICE.md) — 固件来源与许可

开发机为 macOS 或 Windows，没有内核树。编译验证在容器中完成，或在 WSL 中直接执行：

```sh
./scripts/build-in-docker.sh              # 清空 build/kmod/，产物缺失时直接报错
./scripts/verify-in-wsl.sh                # 在 WSL 中执行同样的检查：无需 Docker，无需 root
bash packaging/tests/test-a100-config.sh  # 运行于假根目录，不访问真实 /etc
```

## 许可

GPL-2.0-only。派生自 gpu-unlock 3.0.0-beta，并包含 cmpunlocker 的 PLM 表与 Petri Krohn
的 Booter gadget 链。NVIDIA 固件二进制不属于本仓库，由 `packaging/install.sh` 从 NVIDIA
发行包提取，遵循 NVIDIA 自身的许可条款。详见 [`licenses/`](licenses/) 与
[`firmware/NOTICE.md`](firmware/NOTICE.md)。
