# rmnet-netwatch

设备 APN 默认路由维护模块（Magisk）：把指定 APN 的 `default` 写进指定路由表，WiFi 有上游时让位。
v2 把策略抽成三句话，事件源覆盖「路由/链路/地址变化」，在线判定看接口是否配置 IPv4，常态零轮询。

## 它做什么 / 不做什么

**策略三条**

1. 在 **目标表**（`TABLE_VEH`）维护唯一一条 `default`，dev 取 **受管 APN**（`APN_VEH`）的 `ifname`；
2. 只有该 APN 的接口真实存在且**已配置 IPv4 地址**才更新（在线判定看接口有 IP），掉线或接口消失立即撤掉自己的 `default`；
3. 配置 `WIFI_YIELD=1`（默认）时，WiFi 一有上游就让位（撤），WiFi 断开再补回；
   `WIFI_YIELD=0` 时不参与 WiFi 让位。

**不做**：不改 `ip rule`（`HOTSPOT_NAT=1` 时只增删自己那条 `iif <热点口> lookup <TABLE_VEH>`）、不动其它表、不动原生写入的 `/32` 域名路由、不接管 WiFi、不碰 IPv6。

**热点共享兜底（`HOTSPOT_NAT=1`，默认关闭）**：本 ROM 的 apn1/2/3 是「影子数据连接」——只写 `net.lte.<apn>.*` 属性并发 `CONNECTIVITY_CHANGE_FUNCTION` 广播，没有注册成 Android `Network`，所以 AOSP Tethering 永远找不到上游，热点客户端连上却上不了网。开启后，在「目标表 `default` 正是本模块为 APN 写的那条」且热点口已配 IPv4 时，用自定义链 `rnw_hs_*` 补 SNAT / FORWARD 放行 / DNS 劫持；热点关闭、APN 掉线或让位给 WiFi 时自动整链撤回。

**行为矩阵**（列 = `WIFI_YIELD` 取值）

| APN 状态 | WiFi 有上游 | `WIFI_YIELD=1`（让位） | `WIFI_YIELD=0`（不让位） |
|---|---|---|---|
| 连接 | 否 | 写入/保持 `default` | 写入/保持 `default` |
| 连接 | 是 | 撤掉自己的 `default` | 写入/保持 `default` |
| 掉线 | 任意 | 撤掉自己的 `default` | 撤掉自己的 `default` |
| 接口不存在 | 任意 | 撤掉自己写的残条（认领 + `proto` 对得上才删） | 同左 |

## 实现（`src/rmnet_netwatch.c`）

单一 C 实现，进程内完成所有维护，不 fork `ip` / `getprop`（仅 `HOTSPOT_NAT=1` 的热点兜底会 fork `iptables`/`ip`）：

- **事件源**：`NETLINK_ROUTE` 直接订阅（无子进程），APN 上下线伴随链路/地址事件，无需单独监听属性；
- **每次维护**：netlink 报文 + `__system_property_get`，零 fork；
- **事件处理**：排空队列 + 150ms 去抖，合并后 tick 一次；
- **WiFi 判定**：同名表 + 任意表里 `oif=<WIFI_IF>` 的 default，取并集；
- **认领保护**：写路由固定 `proto=static`；删除前既核对 `OWN_FILE` 里的 dev，也核对表里那条 default 的 `proto`——只有与之都一致（即本模块自己写的）才删。写模式由 `SET_MODE` 决定（`add` 不覆盖已有、`replace` 覆盖）；表里已有同 dev 但 `proto` 不同的 default 时**不认领**（认领了也删不掉）。
- **锁**：mkdir 目录 + pid 存活检测；建锁失败（权限/只读/磁盘满）单独打 `ERROR: 建锁目录 … 失败（errno: …）` 并以错误码退出，不再误报「另一个实例在跑」；
- **日志**：启动时超过 1MB 截断，运行满一周清空一次；去重统一在 `logmsg()` 里做两层——相邻正文完全相同直接丢弃（时间戳不参与比较），带键的提示（如 `KEEP`、热点 iptables 告警）同键只记一次、键被清除后重新记，避免每个事件刷同一条；
- **热点兜底**（仅 `HOTSPOT_NAT=1`）：进程内 `fork` + `execv` 调 `IPTABLES_BIN`/`IP_BIN`（默认 `/system/bin/iptables`、`/system/bin/ip`）（只在这条路径上 fork，默认关闭时零 fork）；规则放 `rnw_hs_post` / `rnw_hs_pre` / `rnw_hs_fwd` 三条自定义链，挂在 `POSTROUTING` / `PREROUTING` / `FORWARD` 首位；每条先 `-C` 再按需 `-I/-A`（幂等、不产生重复行）；下发/修补后按 `HOTSPOT_RECHECK_SEC` 复核、最多 `HOTSPOT_RECHECK_TIMES` 次即停（之后回到纯事件驱动、无周期唤醒），用于补回被 netd 刷掉的跳转；退出时整链删除 + 删 `ip rule`；生效期间在 `/dev/rmnet-netwatch.hs` 落一个标记，启动/退出看到标记就清一次残留，所以把 `HOTSPOT_NAT` 改回 `0` 也能关掉上次留下的规则（换过 `HOTSPOT_IF` 的旧跳转例外，需重启设备）；
- **配置/日志/CLI**：读配置文件（路径由 `CONF` 环境变量指定，KEY=VAL 语法）；配置项也可用环境变量覆盖。

```bash
make                            # 构建两个 ABI（默认目标 all；需要 NDK）
make bin/rmnet_netwatch-arm64   # 只构建 arm64
make clean
```

NDK 默认取 `~/Library/Android/sdk/ndk/27.1.12297006`，可用 `make NDK=/path/to/ndk` 覆盖；API 默认 29（`make API=30` 可改）。产物落在 `bin/`，该目录已加入 `.gitignore`，不随源码提交（clone 后先 `make` 再打 zip）。

### 省电相关的设计

- **零 fork**：只有一个进程、一个 netlink socket，不常驻子进程。
- **事件过滤**：只对「受管表、WiFi 网口、APN 网口」相关的路由/链路事件做维护；别的表的路由 churn（VPN、其它 APN、别人往别的表加 /32）直接忽略。地址事件只看 IPv4——APN/WiFi 上下线必然带 IPv4 地址变化，IPv6 隐私临时地址轮换不唤醒；不按接口名过滤，因为 IPv4 地址事件本身很少，也避免名字/属性滞后带来漏事件的风险。
- **突发合并**：一次变更常带多条报文，排空 + 150ms 去抖后维护一次。**注意**：模块自身写/删目标表 `default` 会产生一条目标表路由事件，因此每次真实变更实际是「1 次维护 + 1 次幂等复查」（约 2 次 `dump`）；复查只读不写，不影响正确性。
- **稳态只 dump 一次**：只有真的改了路由才重扫；没改动时一次 tick 只做 1 次路由 dump。
- **缓存**：rt_tables 解析成功后缓存（失败则下次 tick 重试）；`if_nametoindex` 这类系统调用只在 tick 时做。
- **不持有 wakelock、不起定时器线程**：空闲时进程阻塞在 `poll()`，不阻止 CPU 深睡，**没有任何周期唤醒**，纯事件驱动。
- **事件丢失自愈**：netlink 收包缓冲调到 1MB；若仍发生 `ENOBUFS`（内核丢事件），立刻强制一次全量重扫。
- **接口有 IP 即在线**：在线判定用 `SIOCGIFADDR` 查接口是否已配置 IPv4（客观事实）。
- **不 fork `date`**：日志时间戳用 `localtime_r` 生成。

设备上用：

```bash
adb push bin/rmnet_netwatch-arm64 /data/local/tmp/
adb shell su 0 /data/local/tmp/rmnet_netwatch-arm64 status
adb shell su 0 /data/local/tmp/rmnet_netwatch-arm64        # 常驻；加 DRY=1 只打计划不改路由
```

装进模块后 `service.sh` 会拉起二进制（`bin/rmnet_netwatch-<abi>`），二进制缺失时打印错误并重试；进程退出/崩溃 10 秒后也会被重新拉起。

**回归测试**（设备端，需要 `adb root`；只动表 30/表 40 与 `radio0`/`wlan0`/`lo`，跑完自动回滚）：

```bash
make test                        # = tests/run_all.sh：构建 + 推送 + 跑两套用例
HOTSPOT_SLOW=0 make test         # 跳过热点 30s 自愈的慢用例
tests/core_test.sh               # 设备上单独跑核心用例（BIN=... sh core_test.sh）
```

- `tests/core_test.sh`（76 项）：启动收敛与认领、幂等、WiFi 让位/补回、认领保护（`KEEP` 只记一次）、`proto` 非 static 跳过/不认领、掉线/接口消失撤默认、在线判定（地址事件驱动）、`SET_MODE=add`、`FORCE_DEL`、`DRY`、事件过滤（无关表/无关网口/IPv6 地址不唤醒、`WATCH_TABLES` 唤醒）、单实例锁与残留锁接管、锁目录建不了报 `ERROR`、日志超 1MB 截断、子命令、环境变量优先、退出清理。
- `tests/hotspot_nat_test.sh`（20 项）：`HOTSPOT_NAT` 的 SNAT/DNS/FORWARD/`ip rule` 下发、幂等、DNS 切换、APN 掉线整链撤回、跳转与 DNS 规则被外部清掉后的定时自愈、退出全清。

**验证方式**：回归用 `DRY=1` 启动常驻（日志里应出现 `[dry] ip route replace|add default dev … table <TABLE_VEH>`，按 `SET_MODE` 决定是 `replace` 还是 `add`；`ip route show table <TABLE_VEH>` 前后不变），确认无误后再以 `DRY=0` 正式拉起，对比该表前后变化。

## 事件源与耗电

v2 的唤醒来源只有两类，且后一类是「异常兜底」：

| 场景 | 机制 | 成本 |
|---|---|---|
| 路由/链路/地址变化（表被 flush、WiFi 通断、APN 接口配 IP/清 IP） | `NETLINK_ROUTE` 订阅 | 路由/链路事件按「目标表 / WiFi / APN 网口」过滤，地址事件只看 IPv4；其它 churn 直接忽略 |
| 事件丢失 | `ENOBUFS` 立即强制重扫 | 丢事件时一次全量重扫 |

netlink 拿不到时（老内核 / 权限 / SELinux）才退化为 `POLL_INTERVAL`（默认 5s）轮询。

## 安装

Magisk 管理器「从本地安装」zip 后重启；或手动把仓库内容放到 `/data/adb/modules/rmnet-netwatch/`。打包 zip 时带上 `module.prop`、`META-INF/`、`customize.sh`、`service.sh`、`config.conf`、`bin/`（`bin/` 是 `make` 的产物，`README.md`、`src/` 可不带）。

CI 会自动构建并打包：push 到 `main` / `release/**` 或提 PR 时，Actions 里可下载 `rmnet-netwatch-magisk-v<版本>` 产物；推 `v*` tag 时 zip 和 `SHA256SUMS.txt` 会自动挂到对应 Release。

打包规则（避免 Release 里堆出多个 zip）：

- 包名以 **tag** 为准（`v2.0.1` → `rmnet-netwatch-v2.0.1.zip`），且要求与 `module.prop` 的 `version=` **完全一致**，不一致 CI 直接失败——所以改版本要「先改 `module.prop` 再打 tag」；
- `dist/` 里只允许一个 zip，多出来直接报错；上传用精确路径，不做 `*.zip` 通配；
- 重打/重跑同一个 tag 时，上传前会删掉该 Release 里文件名不匹配的旧资产，正常情况下 Release 里只有「一个 zip + `SHA256SUMS.txt`」两个文件。

## 配置（`config.conf`）

> 命名说明：`TABLE_VEH` / `APN_VEH` 里的 `VEH` 是历史命名，语义就是「受管（target）」——
> 它们**互相独立**：表号改成 `20` 只是换了一张受管的表，APN 仍然是 `APN_VEH` 指定的那个；
> 反之把 `APN_VEH` 改成 `apn3` 也不会自动换表。两者组合由你决定（例如 `TABLE_VEH=20` + `APN_VEH=apn3`）。

| 配置项 | 默认 | 说明 |
|---|---|---|
| `TABLE_VEH` | `20` | 目标表（往哪张表写 `default`）；必须与原生 `ip rule` 里对应那张表一致。填 `main` / `254` 表示默认表 |
| `SET_MODE` | `replace` | 写 default 的模式：`replace`=替换（覆盖表里已有 default）；`add`=追加（已有则不动）。main 这类共享表建议 `add`，独占表用 `replace` |
| `FORCE_DEL` | `0` | `SET_MODE=replace` 时撤销是否强制：`1`=跳过认领检查直接删；`0`=只删自己写的（默认）。注意：无论取值，删除都只匹配 `proto=static` 的路由，原生 `via` 形式或非 static 的 default 删不掉（见「已知限制」） |
| `WATCH_TABLES` | `（空）` | 额外监听的路由表（逗号分隔表号/表名，如 `10,30` 或 `main,30`）：这些表的路由增删也触发维护。留空 = 不额外监听（默认只监听目标表 + WiFi） |
| `APN_VEH` | `apn3` | 受管 APN 序号，通过属性 `net.lte.<apn>.ifname` 定位接口（本 ROM 实测：apn1 对应控制链路、apn3 对应娱乐链路、apn2 备用；模块只写你配的那一个） |
| `WIFI_IF` | `wlan0` | 判定 WiFi 上游：该网口的同名路由表里有 `default`，**或**任意表里有 `oif=该网口` 的 `default`，即视为 WiFi 在线（只判断「路由有 default」，不做实际可达性探测） |
| `WIFI_YIELD` | `1` | WiFi 让位开关：`1`=WiFi 有上游时让位（撤 default）；`0`=不让位。热点/Portal 认证/无外网 WiFi 也会因「路由有 default」被误判为上游（见「已知限制」） |
| `HOTSPOT_NAT` | `0` | 热点共享兜底：`1`=热点口就绪且本模块占用目标表时补 SNAT/FORWARD/DNS；`0`=关闭（行为与旧版完全一致） |
| `HOTSPOT_IF` | `softap0` | 热点（AP）接口名。本 ROM 的 `vendor/etc/wifi/icm.conf` 与 overlay `config_tether_wifi_regexs` 都是 `softap0` |
| `HOTSPOT_RULE` | `1` | `1`=补 `ip rule iif <HOTSPOT_IF> lookup <TABLE_VEH> pref <HOTSPOT_RULE_PREF>`，让热点客户端的转发流量也进目标表；目标表为 `main` 时自动跳过 |
| `HOTSPOT_RULE_PREF` | `15000` | 上面那条 `ip rule` 的优先级（1~32765）；退出时按 `iif`+`lookup` 删除、不看优先级 |
| `HOTSPOT_DNS` | `（空）` | DNS 劫持目标；留空自动取 `net.<APN 接口>.dns1`（原生在 apn3 建立时写入），再退 `net.dns1`；取不到合法 IPv4 则不做 DNS 劫持 |
| `IPTABLES_BIN` | `/system/bin/iptables` | 热点兜底调用的 iptables 路径（个别 ROM 在 `/vendor/bin/iptables`，或需换成 `iptables-nft`） |
| `IP_BIN` | `/system/bin/ip` | 热点兜底调用的 ip 路径 |
| `HOTSPOT_RECHECK_SEC` | `30` | 下发/修补后定时复核的间隔（秒） |
| `HOTSPOT_RECHECK_TIMES` | `3` | 每次下发/修补后复核几次；`0`=完全不复核（只靠事件） |
| `DEBOUNCE_MS` | `150` | 突发事件合并窗口（毫秒），一次变更的多条报文只维护一次 |
| `POLL_INTERVAL` | `5` | netlink 不可用时的退化轮询间隔（秒） |
| `LOG` / `LOCK_DIR` | `/data/local/tmp/rmnet-netwatch.log` / `/dev/rmnet-netwatch.lock.d` | 日志（启动时超 1MB 截断、运行满一周清空）；锁放在 tmpfs（`/dev`，重启自动清空）上避免跨重启残留，锁是 **mkdir 目录**，不要改成文件 |
| `OWN_FILE` | `/data/local/tmp/rmnet-netwatch.own` | 记录「本模块写进目标表的那条 default 是哪个 dev」；删除前核对，只有能对上才删，避免误删别人写的 default |
| `DRY` | `0` | `1`=只打日志不落盘 |

### `SET_MODE` 行为说明

写 `default` 时，`SET_MODE` 决定「目标表里已有一条 default 且 dev 不同」时的处理：

| 表里已有 default？ | dev 是否一致 | `replace` | `add` |
|---|---|---|---|
| 无 | — | 写入 | 写入 |
| 有 | 一致 | 跳过（幂等，无日志） | 跳过（幂等，无日志） |
| 有 | 不同（别人/旧的） | **覆盖**（replace） | **跳过不动**，打 `KEEP …不覆盖（add 模式）` |

`add` 模式的本意是「不覆盖已有 default」：只要目标表里已经存在任何一条 default（无论 dev 是否一致），就跳过不写——避免把单条 default 意外变成多路径（ECMP 分流）；仅当表为空时才写入。

配置文件路径由 `CONF` 环境变量指定（`service.sh` 已设为模块内的 `config.conf`）；改配置后需重启模块（v2 不做热重载）。配置项也可用环境变量临时覆盖，如 `su 0 env TABLE_VEH=10 APN_VEH=apn1 CONF=… "$BIN"`。

## 使用

```bash
B=/data/adb/modules/rmnet-netwatch/bin/rmnet_netwatch-$(getprop ro.product.cpu.abi | grep -q arm64 && echo arm64 || echo arm)

su 0 "$B" status      # 只读体检：APN 接口/IPv4、WiFi 判定、目标表 default（含 proto）；输出同时追加到 LOG
su 0 "$B"             # 常驻（正常由 service.sh 开机拉起）
su 0 env DRY=1 CONF=/data/adb/modules/rmnet-netwatch/config.conf "$B"   # 演练：常驻但只打 [dry] 计划，不改路由
tail -f /data/local/tmp/rmnet-netwatch.log
```

## 排障

- **想看事件有没有被触发**：日志里 `SET ta<N> -> …` / `DEL ta<N>` 的时间戳应紧跟 WiFi 开关或 APN 切换；一小时一条都没有说明没事件，不是进程死了（纯事件驱动，没事件不打日志）。
- **受管表用不了**：`ip rule` 里应能看到 `lookup <TABLE_VEH>` 指向目标表；本模块默认不补规则，缺失需由原生组件或手动补（唯一例外：`HOTSPOT_NAT=1` 且 `HOTSPOT_RULE=1` 时会为热点流量补一条 `iif <HOTSPOT_IF> lookup <TABLE_VEH>`）。
- **APN 接口无 IPv4 / `ifname` 为空**：未插物联网卡或数据未激活，属正常。
- **WiFi 连着时目标表没有 default**：`WIFI_YIELD=1` 时设计如此（WiFi 优先让位），不是故障；`WIFI_YIELD=0` 则不会撤。
- **日志出现 `KEEP …不是本模块写的，不删`**：目标表里那条 default 是别人（netd/WiFi/原生组件）写的，不是本模块的（认领记录在 `OWN_FILE`），属正常保护。同类 `KEEP` 只在首次出现时记一条；状态不变时后续 tick 的 `TICK` 行与上文完全相同，会一起被相邻去重丢掉，所以稳态日志是安静的（想看每轮都刷，把 `LOG` 指到 `/dev/null` 之外没办法——这是设计如此）。
- **反复 “another instance is running”**：确实已有常驻实例（看 `cat /dev/rmnet-netwatch.lock.d/pid`）。若进程早死了还报这个，删除残留锁目录：同一次开机内异常退出可能残留（放 `/dev` tmpfs，重启自动清空），进程启动时也会做 pid 存活检测并自动接管。
- **启动即报 `lock init failed, see <LOG>`**：不是「另一个实例」，而是锁目录建不出来——查日志里的 `ERROR: 建锁目录 … 失败（errno: …）`，通常是 `LOCK_DIR` 指到了只读/无权限路径。
- **热点客户端连上但没网**：`HOTSPOT_NAT=0` 时属预期——本 ROM 的 apn1/2/3 没注册成 Android `Network`，Tethering 无上游可用。开启 `HOTSPOT_NAT=1` 后看日志 `HOTSPOT on: <热点口> -> <APN 口> dns=…`；若没有，按顺序查 `ip -o -4 addr show <HOTSPOT_IF>`（热点口是否已配 IP）、`net.lte.<APN>.ifname`、`ip route show table <TABLE_VEH>`（default 是否本模块所写）。客户端 DNS 仍失败时显式指定 `HOTSPOT_DNS=`（运营商 DNS 或 `223.5.5.5`）。
- **热点兜底规则是否生效**：
  ```bash
  su 0 iptables -t nat -S | grep rnw_hs
  su 0 iptables -t filter -S rnw_hs_fwd
  su 0 ip rule show | grep "iif softap0"
  ```
  正常应看到 `rnw_hs_post -o <APN口> -j MASQUERADE`、`rnw_hs_pre -p udp/tcp --dport 53 -j DNAT --to-destination <dns>`、`rnw_hs_fwd` 两条 ACCEPT，以及 `15000: from all iif softap0 lookup <TABLE_VEH>`。
- **日志里出现 `WARN: netlink monitor open failed … fall back to polling`**：netlink 订阅没开成（老内核/权限/SELinux），进程会退化成 `POLL_INTERVAL`（默认 5s）轮询，功能不受影响，只是不再零唤醒。

排障时先确认现场的规则、路由和属性：

```bash
su 0 ip rule show            # 确认受管表在规则链里的位置
su 0 ip route show table <TABLE_VEH>
su 0 getprop net.lte.apn3.ifname   # 确认受管 APN 的接口名
```

## 已知限制

- 只维护 IPv4 的 `default`；IPv6 未接管。
- 与原生网络组件抢同一张表：本模块仍属补丁式实现，长期方案应把 `default` 逻辑写进原生组件，本模块只作兜底。
- **目标表应只有一条 `default`**：模块按「唯一一条 default」设计。`scan_cb` 只记住 dump 顺序**最后一条** default 的 dev，删除也只删一条。若目标表出现多条 default（比如与原生组件写成不同 `proto`/`metric` 而并存），模块只会管理其中一条，可能出现「看着有、只改一条、撤不干净」——此时需先把目标表收敛到单条，或改用独占表。
- **只接管 `proto=static` 的 default**：模块写/删 default 都固定 `proto=static` + `scope=link`、不带网关。认领也同样要求 `proto=static`——表里若已有同 dev 但 `proto=kernel/boot/…` 的 default，模块只打 `KEEP …不认领`，不会接管、也不会删除。`FORCE_DEL=1` 只跳过「认领一致性检查」，不改变「删除的 proto 匹配」——原生 `via <gw>` 形式或非 static 的 default 删不掉（只留 `FAIL`）；`SET_MODE=replace` 覆盖时也只替换同 key 的 static 路由，不会顶掉原生的 via 路由。
- **WiFi「有上游」只判断路由、不判断可达性**：`wifi_has_default` 只看「WiFi 命名表有 default / 任意表有 `oif=wlan0` 的 default」。连上但无外网、需 Portal 认证、或手机热点没开数据转发时，WiFi 仍会被判为「有上游」从而让位撤掉蜂窝 default，导致全局断网。这是省电（零探测）与准确性的权衡，v2 不主动探测可达性。
- **热点兜底的边界**：只劫持 UDP/TCP 53 的明文 DNS，DoH/DoT（443/853）不受影响；`HOTSPOT_RULE` 补的规则只对 `iif <HOTSPOT_IF>` 生效，若真机热点口不是 `softap0` 需改 `HOTSPOT_IF`；该功能只解决「有 IPv4 出口但没有 NAT/DNS」的情况，若运营商对共享做 TTL/UA 检测或热点本身被系统限制（系统自带的流量套餐/热点策略），模块不介入。
- 卸载模块后，已运行的常驻进程与 `service.sh` 兜底循环会持续到下次重启（Magisk 卸载不终止已运行进程，本模块未提供 uninstall 钩子）；**重启后**模块不再拉起，路由由原生逻辑恢复。卸载后若要立即停止维护：`su 0 kill $(cat /dev/rmnet-netwatch.lock.d/pid 2>/dev/null) 2>/dev/null`（进程退出后，因二进制已随模块删除，`service.sh` 也不会再拉起它）。
