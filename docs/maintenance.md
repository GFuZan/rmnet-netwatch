# 维护指南

安装和常用设置见 [README](../README.md)。

## 查看状态与演练

在设备的终端或 `adb shell` 中运行以下命令。它会显示 APN 接口及其 IPv4 地址状态、Wi-Fi 判定、目标表默认路由和最近的日志。

```sh
module_dir=/data/adb/modules/rmnet-netwatch
case "$(getprop ro.product.cpu.abi)" in
  arm64*) binary="$module_dir/bin/rmnet_netwatch-arm64" ;;
  *) binary="$module_dir/bin/rmnet_netwatch-arm" ;;
esac
su 0 env CONF="$module_dir/config.conf" "$binary" status
```

`status` 会把结果追加到日志。常驻模式由 `service.sh` 在开机完成后启动，进程退出或二进制缺失时，脚本会在 10 秒后重试。

在模块配置中设 `DRY=1` 并重启设备即可演练。日志里的 `[dry] ip route …` 会显示预定操作，`ip route show table 20` 的结果保持不变。确认后改回 `DRY=0` 再重启。手动运行二进制时，可用 `CONF` 指定配置文件，环境变量的设置优先于文件内容。

## 路由与热点设置

`TABLE_VEH` 和 `APN_VEH` 分别指定路由表和移动数据连接，各自独立生效。例如 `TABLE_VEH=20` 和 `APN_VEH=apn3` 表示在表 `20` 里设置指向 `apn3` 的默认路由。系统已有的 `ip rule` 决定哪些流量查这张表。填 `main` 或 `254` 表示主表。

- `SET_MODE=add` 在目标表已有默认路由时保留现状，适合共用表。`replace` 允许替换同一个路由键匹配的默认路由，适合专用表。
- 模块添加的是 `proto=static`、`scope=link` 的 IPv4 默认路由，直接指向 APN 接口。默认删除前会核对 `OWN_FILE` 记录的接口和路由的 `proto`。在 `replace` 模式下，`FORCE_DEL=1` 只跳过归属检查，删除仍要求匹配静态路由。
- 目标表按只有一条默认路由设计。若多条默认路由并存，模块只跟踪扫描到的最后一条，替换或清理可能只影响其中一条。标准配置下，系统现有的策略规则、其他表、IPv6 路由和具体目的地址的路由由系统继续管理。
- APN 接口名来自 `net.lte.<apn>.ifname`。系统给该接口配置了 IPv4 地址时，模块才把它视作就绪。
- Wi-Fi 判定依据 `WIFI_IF`（默认 `wlan0`）的同名路由表里存在默认路由，或任意表里存在指向该接口的默认路由。遇到需认证或无法访问外网的 Wi-Fi，这一判定仍可成立。
- `WATCH_TABLES` 可额外关注逗号分隔的表号或表名，如 `10,30` 或 `main,30`。完整参数、默认值和说明见 [配置文件](../config.conf)。

部分 ROM 只通过属性和广播公布 APN 连接，Android 自带的热点共享找不到这些连接。设 `HOTSPOT_NAT=1` 后，热点接口已配置 IPv4、目标表的默认路由指向模块选中的 APN 时，模块会补上源地址转换、转发和 DNS 规则。热点关闭、APN 掉线或让位给 Wi-Fi 时会撤回这些规则。

- `HOTSPOT_IF` 默认是 `softap0`，按设备实际热点接口填写。
- `HOTSPOT_RULE=1` 时会为热点接口添加一条查目标表的规则，优先级由 `HOTSPOT_RULE_PREF` 指定，默认 `15000`。
- 回程路由：`HOTSPOT_ROUTE=1`（默认）且热点兜底生效时，模块会把热点接口的 IPv4 网段写进 `TABLE_VEH`，避免目的为热点客户端的回包命中表内 default 被送回 APN。热点关闭、APN 掉线或 Wi-Fi 让位时随兜底规则一并清理，且只清理模块自己写入过的网段。设为 `0` 则完全不写也不删回程路由。
- `HOTSPOT_DNS` 留空时先取 `net.<APN 接口>.dns1`，再取 `net.dns1`。有有效的 IPv4 DNS 时，规则仅处理明文 UDP/TCP 53 查询。热点共享仍取决于设备和运营商的热点设置。
- `IPTABLES_BIN` 和 `IP_BIN` 分别默认为 `/system/bin/iptables` 和 `/system/bin/ip`，可按 ROM 调整。

## 进阶排查

下面的命令在设备上执行，以默认的表 `20`、连接 `apn3` 和热点接口 `softap0` 为例。请替换为设备配置中的值。

```sh
su 0 ip rule show
su 0 ip -4 route show table 20
su 0 getprop net.lte.apn3.ifname
su 0 ip -o -4 addr show softap0
```

- 出现 `KEEP …不覆盖` 表示 `add` 模式保留了表中的默认路由。出现 `KEEP …不是本模块写的，不删` 或 `KEEP …不认领` 表示模块保留了归属或类型不匹配的路由。
- 出现 `another instance is running` 时，可在 `/dev/rmnet-netwatch.lock.d/pid` 查看现有进程的 PID。启动时会检测 PID 是否存活并尝试接管残留锁。
- 出现 `lock init failed` 时，查看日志中的 `ERROR: 建锁目录`，确认 `LOCK_DIR` 的父目录可写。
- 出现 `netlink monitor open failed … fall back to polling` 时，模块会按 `POLL_INTERVAL` 继续检查网络状态，默认每 5 秒检查一次。
- 开启热点共享后，日志应出现 `HOTSPOT on`。如果没有，依次确认热点接口已拿到 IPv4、APN 接口已就绪、目标表的默认路由指向该 APN。DNS 仍异常时可在 `HOTSPOT_DNS` 填写设备可用的 IPv4 DNS。

查看热点规则时可用以下命令。

```sh
su 0 iptables -t nat -S | grep rnw_hs
su 0 iptables -t filter -S rnw_hs_fwd
su 0 ip rule show | grep 'iif softap0'
```

## 工作原理

模块由一个 C 程序维护路由和接口状态。源码见 [rmnet_netwatch.c](../src/rmnet_netwatch.c)。

- 通过 `NETLINK_ROUTE` 监听路由、链路和 IPv4 地址变化。路由和链路事件按配置过滤，一次变动引发的多条通知合并处理，窗口由 `DEBOUNCE_MS` 控制，默认 `150` 毫秒。
- 稳定时等待事件。常规维护通过 netlink 和 Android 系统属性完成，无需启动 `ip` 或 `getprop`。收到 `ENOBUFS` 时立即重扫路由。模块自己写入或删除路由后，也会收到对应事件并复查。
- 日志启动时超过 1 MB 会截断，运行满一周清空一次。相邻重复正文会去重，`KEEP` 等提示在同一个状态下只记录一次。锁是 `LOCK_DIR` 指定的目录，默认位于 `/dev`，重启时自动清空。
- 热点共享通过 `iptables` 和 `ip` 管理 `rnw_hs_post`、`rnw_hs_pre`、`rnw_hs_fwd` 及相关跳转。模块在写入或修补规则后做有限次复核，用于处理系统重新生成规则的情况。`HOTSPOT_RECHECK_SEC` 默认 `30`，`HOTSPOT_RECHECK_TIMES` 默认 `3`。
- 热点规则生效时会在 `/dev/rmnet-netwatch.hs` 写标记，启动时据此清理残留。若修改过 `HOTSPOT_IF`，重启设备可清掉旧接口对应的残留规则。

## 构建、打包与测试

在开发机上用 Android NDK 构建。Makefile 默认使用 `~/Library/Android/sdk/ndk/27.1.12297006`，默认 API 为 `29`。

```sh
make
make bin/rmnet_netwatch-arm64
make NDK=/path/to/ndk API=30
make clean
```

`make` 会在 `bin/` 下生成 arm64 和 32 位 arm 二进制。自行打包时，将 `module.prop`、`META-INF/`、`customize.sh`、`service.sh`、`config.conf`、`bin/` 放在 ZIP 根目录。可参考 [打包工作流](../.github/workflows/build-module.yml)。

推送到 `main`、`release/**` 或提交 PR 时，GitHub Actions 会生成 `rmnet-netwatch-magisk-v<版本>` 构建产物。推送 `v*` 标签时，标签去掉开头的 `v` 后应与 `module.prop` 的 `version` 完全一致。工作流会上传 `rmnet-netwatch-v<版本>.zip` 和 `SHA256SUMS.txt`，重跑时会清理同一 Release 里名称不匹配的旧资产。

回归测试需要已经启动、支持 `adb root` 的测试设备。测试会改动表 `30`、表 `40`、`radio0`、`wlan0`、`lo` 和热点规则，完成后自动清理。

```sh
make test
HOTSPOT_SLOW=0 make test
```

- 核心测试覆盖路由写入与撤回、Wi-Fi 优先、保留已有路由、事件过滤、单实例锁和命令行行为。[测试脚本](../tests/core_test.sh)
- 热点测试覆盖热点转发、DNS、策略路由、规则修补和退出清理。`HOTSPOT_SLOW=0` 会跳过定时复核的慢用例。[测试脚本](../tests/hotspot_nat_test.sh)
