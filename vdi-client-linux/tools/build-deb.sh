#!/usr/bin/env bash
# ===========================================================================
# VDI Client DEB 包构建脚本
# 用法: sudo ./build-deb.sh [版本号]
# 默认版本: 1.0.0
# ===========================================================================
set -euo pipefail

VERSION="${1:-1.0.0}"
# 运行 VDI 客户端的 kiosk 用户：USB 自动挂载必须以该用户身份进行，
# 否则 vfat/exfat/ntfs 会被挂成 root 所有，虚拟机里的盘只读。
# 可在构建时覆盖：VDI_USER=xxx ./build-deb.sh
VDI_USER="${VDI_USER:-kk}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BASE_DIR="$(realpath "$SCRIPT_DIR/..")"
PARENT_DIR="$(realpath "$BASE_DIR/..")"
FREERDP_DIR="$(realpath "$PARENT_DIR/freerdp-3.28.0/install")"
QF_DIR="$(realpath "$PARENT_DIR/qfreerdp-master")"
BUILD_DIR="$BASE_DIR/build"

# Debian 包名只允许小写字母、数字、'-'、'+'，不能含下划线
PKG_NAME="thinos-client"
PKG_DIR="/tmp/${PKG_NAME}_${VERSION}_amd64"
ARCH="amd64"
DEB_NAME="thinos_client_${ARCH}.deb"

echo "=== 构建 VDI Client DEB 包 v${VERSION} ==="

# ---- 0. 清理 ----
rm -rf "$PKG_DIR"

# ---- 1. 创建目录结构 ----
mkdir -p "$PKG_DIR/DEBIAN"
mkdir -p "$PKG_DIR/usr/bin"
mkdir -p "$PKG_DIR/usr/lib/vdi-client"
mkdir -p "$PKG_DIR/usr/share/vdi-client/MyTestApp"
mkdir -p "$PKG_DIR/usr/share/icons/hicolor/256x256/apps"
mkdir -p "$PKG_DIR/usr/share/applications"
mkdir -p "$PKG_DIR/usr/share/polkit-1/rules.d"
mkdir -p "$PKG_DIR/etc/udev/rules.d"
mkdir -p "$PKG_DIR/usr/lib/systemd/system"

# ---- 2. control 文件 ----
cat > "$PKG_DIR/DEBIAN/control" << EOF
Package: ${PKG_NAME}
Version: ${VERSION}
Section: net
Priority: optional
Architecture: ${ARCH}
Depends: qml6-module-qtquick-controls,
         libqt6dbus6,
         polkitd,
         udisks2,
         systemd-timesyncd,
         dmidecode,
         network-manager,
         iputils-ping,
         openssh-server,
         wlr-randr,
         brightnessctl,
         ddcutil,
         pipewire,
         pipewire-pulse,
         wireplumber,
         libwayland-client0,
         libspdlog1.15,
         libusb-1.0-0,
         libpulse0,
         libasound2t64,
         libgl1,
         libgles2,
         libva2,
         libvdpau1,
         libfuse3-4,
         libavcodec61,
         libavutil59,
         libswscale8,
         libswresample5
Maintainer: VDI Client Team <vdi@example.com>
Description: VDI Remote Desktop Client
 A Qt6/QML based remote desktop client using FreeRDP 3.28,
 part of the VDI Client suite. Provides RDP connectivity
 with USB redirection, clipboard, audio, and camera support.
EOF

# ---- 3. postinst 脚本（安装后配置） ----
cat > "$PKG_DIR/DEBIAN/postinst" << 'POSTINST'
#!/bin/sh
set -e

case "$1" in
    configure)
        # USB 权限：确保 libusb 可以访问 USB 设备
        if [ ! -f /etc/udev/rules.d/99-vdi-client-usb.rules ]; then
            echo 'SUBSYSTEM=="usb", GROUP="plugdev", MODE="0660"' > /etc/udev/rules.d/99-vdi-client-usb.rules
        fi

        # 上面的规则把 /dev/bus/usb/* 设为 root:plugdev 0660，运行用户必须属于
        # plugdev，否则 libusb_open 失败：USB 列表设备名空白、虚拟机里也没有设备。
        # 组成员关系只对新进程生效，安装后需要重启（或重启 user@<uid>.service）。
        if getent group plugdev >/dev/null 2>&1 && id "@VDI_USER@" >/dev/null 2>&1; then
            if ! id -nG "@VDI_USER@" 2>/dev/null | tr ' ' '\n' | grep -qx plugdev; then
                usermod -aG plugdev "@VDI_USER@" 2>/dev/null || true
                echo "VDI Client: added @VDI_USER@ to plugdev; reboot required for USB redirection."
            fi
        fi

        # V4L 摄像头权限：确保 /dev/video* 可访问（摄像头重定向）
        # 使用 MODE="0666" 使所有本地用户可直接访问摄像头，无需额外加入 video 组
        if [ ! -f /etc/udev/rules.d/99-vdi-client-camera.rules ]; then
            echo 'SUBSYSTEM=="video4linux", MODE="0666"' > /etc/udev/rules.d/99-vdi-client-camera.rules
        fi

        # 内置屏背光权限：/sys/class/backlight/*/brightness 默认 root 独占，
        # 放宽为任意本地用户可写（kiosk 场景），使 brightnessctl 可直接使用
        if [ ! -f /etc/udev/rules.d/99-vdi-client-backlight.rules ]; then
            echo 'SUBSYSTEM=="backlight", ACTION=="add", RUN+="/bin/chmod 0666 /sys/class/backlight/%k/brightness"' > /etc/udev/rules.d/99-vdi-client-backlight.rules
        fi

        # 外接屏 DDC/CI 权限：/dev/i2c-* 默认 root 独占，放宽为可读写，使 ddcutil 可直接使用
        if [ ! -f /etc/udev/rules.d/99-vdi-client-i2c.rules ]; then
            echo 'KERNEL=="i2c-[0-9]*", SUBSYSTEM=="i2c-dev", MODE="0666"' > /etc/udev/rules.d/99-vdi-client-i2c.rules
        fi

        # ddcutil 依赖 i2c-dev 模块，确保开机自动加载
        if [ ! -f /etc/modules-load.d/i2c-dev.conf ]; then
            echo i2c-dev > /etc/modules-load.d/i2c-dev.conf
        fi
        modprobe i2c-dev 2>/dev/null || true

        # ---- USB 存储自动挂载（cage 最小化镜像需要） ----
        # rdpdr 只重定向“已挂载”的介质；Debian 最小化 + cage 没有任何自动挂载，
        # 这里生成 udev 触发 + udisks2 挂载所需的 4 个运行时文件。
        cat > /etc/udev/rules.d/99-vdi-usb-automount.rules <<'UDEV'
# 带文件系统的 USB 块设备插入时触发 vdi-usb-mount@.service。
# 注意：部分 USB-SATA 桥（UAS 盘常见）会被 ata_id 抢先标成 ID_BUS=ata，
# 只看 ID_BUS=usb 会漏掉这类移动硬盘，因此以 ID_PATH 的 usb 链路为主判据，
# ID_BUS=usb 作为兜底。
ACTION=="add", SUBSYSTEM=="block", ENV{ID_FS_USAGE}=="filesystem", ENV{ID_PATH}=="*-usb-*", TAG+="systemd", ENV{SYSTEMD_WANTS}+="vdi-usb-mount@%k.service"
ACTION=="add", SUBSYSTEM=="block", ENV{ID_FS_USAGE}=="filesystem", ENV{ID_BUS}=="usb", TAG+="systemd", ENV{SYSTEMD_WANTS}+="vdi-usb-mount@%k.service"
UDEV

        cat > /etc/systemd/system/vdi-usb-mount@.service <<'UNIT'
[Unit]
Description=Mount USB filesystem /dev/%i for VDI disk redirection
After=dev-%i.device udisks2.service
Requires=udisks2.service
BindsTo=dev-%i.device

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/lib/vdi-client/vdi-usb-mount.sh mount %i
ExecStop=/usr/lib/vdi-client/vdi-usb-mount.sh unmount %i
TimeoutStartSec=30s
TimeoutStopSec=15s
UNIT

        install -d -m 0755 /usr/lib/vdi-client
        cat > /usr/lib/vdi-client/vdi-usb-mount.sh <<'USBMOUNT'
#!/bin/sh
# 由 vdi-usb-mount@.service 以 root 调用。
#   mount   <devname>  以 @VDI_USER@ 身份通过 udisks2 挂载
#   unmount <devname>  设备移除后清理残留挂载点
set -eu

VDI_USER="@VDI_USER@"
ACTION="${1:-}"
DEVNAME="${2:-}"
[ -n "$ACTION" ] && [ -n "$DEVNAME" ] || exit 2
DEV="/dev/$DEVNAME"

log() { echo "vdi-usb-mount: $*"; }

case "$ACTION" in
mount)
    # 等 udev 把设备节点建出来（最多 5 秒）
    i=0
    while [ ! -b "$DEV" ] && [ "$i" -lt 25 ]; do
        sleep 0.2
        i=$((i + 1))
    done
    [ -b "$DEV" ] || { log "$DEV not present, skip"; exit 0; }

    # 已挂载就不重复挂载
    if [ -n "$(findmnt -rn -S "$DEV" -o TARGET)" ]; then
        log "$DEV already mounted, skip"
        exit 0
    fi

    # 关键：以 kiosk 用户身份挂载，udisks2 会把 vfat/exfat/ntfs 的 uid/gid
    # 设为该用户；以 root 挂载会导致虚拟机里的盘只读（客户端进程写不进去）。
    if ! /usr/sbin/runuser -u "$VDI_USER" -- /usr/bin/udisksctl mount -b "$DEV" --no-user-interaction; then
        log "mount $DEV failed"
        exit 0
    fi
    log "mounted $DEV as $VDI_USER"
    ;;
unmount)
    # udisks2 通常会在设备移除时自行清理，这里兜底处理残留挂载
    findmnt -rn -S "$DEV" -o TARGET | while IFS= read -r target; do
        [ -n "$target" ] || continue
        umount -l "$target" 2>/dev/null || true
        log "lazy unmounted $target"
    done
    ;;
*)
    exit 2
    ;;
esac
USBMOUNT
        chmod 0755 /usr/lib/vdi-client/vdi-usb-mount.sh

        install -d -m 0755 /etc/polkit-1/rules.d
        cat > /etc/polkit-1/rules.d/49-vdi-udisks.rules <<'POLKIT'
// 允许 kiosk 用户挂载/卸载可移动文件系统（VDI 磁盘重定向用）。
// cage 会话属于 linger 的用户管理器，没有 active logind session，
// udisks2 默认策略会落到 auth_admin，因此需要显式放行。
polkit.addRule(function(action, subject) {
    if (subject.user != "@VDI_USER@")
        return polkit.Result.NOT_HANDLED;

    if (action.id == "org.freedesktop.udisks2.filesystem-mount" ||
        action.id == "org.freedesktop.udisks2.filesystem-mount-other-seat" ||
        action.id == "org.freedesktop.udisks2.filesystem-mount-system" ||
        action.id == "org.freedesktop.udisks2.filesystem-unmount-others") {
        return polkit.Result.YES;
    }
    return polkit.Result.NOT_HANDLED;
});
POLKIT
        chmod 0644 /etc/polkit-1/rules.d/49-vdi-udisks.rules

        # 重载 udev 规则
        udevadm control --reload-rules 2>/dev/null || true
        udevadm trigger 2>/dev/null || true
        # 对已插入的块设备补一次 add 事件（trigger 默认是 change，不会命中 add 规则）
        udevadm trigger --action=add --subsystem-match=block 2>/dev/null || true

        # USB 存储自动挂载：cage 最小化镜像默认没有 udisks2，也没有任何
        # 触发挂载的程序；这里确保 udisks2 可用并加载新增的模板单元。
        if command -v systemctl >/dev/null 2>&1; then
            systemctl daemon-reload 2>/dev/null || true
            systemctl enable udisks2.service 2>/dev/null || true
            systemctl start udisks2.service 2>/dev/null || true
        fi

        # SSH 默认禁用：openssh-server 安装后默认开机自启，这里统一关掉（不启动），
        # 由用户在客户端设置页「启用 SSH」手动开启（经 49-vdi-ssh.rules 放行）。
        if command -v systemctl >/dev/null 2>&1; then
            systemctl disable --now ssh.service 2>/dev/null || true
            systemctl disable --now ssh.socket 2>/dev/null || true
        fi

        # 自定义 NTP 服务器：客户端（普通用户）无权写 /etc，故只把期望值写到
        # /var/lib/vdi-client/ntp-server；启用 root .path 单元监听其变化并落盘。
        install -d -m 0755 /var/lib/vdi-client
        if [ ! -f /var/lib/vdi-client/ntp-server ]; then
            : > /var/lib/vdi-client/ntp-server
        fi
        chmod 0666 /var/lib/vdi-client/ntp-server

        # 硬件信息：内存类型（DDR3/4/5）只能由 root 读 SMBIOS（dmidecode）取得，
        # 随包单元在开机时采集一次，结果写到 /var/lib/vdi-client/memory-type 供客户端显示。
        if command -v systemctl >/dev/null 2>&1; then
            systemctl daemon-reload 2>/dev/null || true
            systemctl enable --now vdi-ntp-apply.path 2>/dev/null || true
            # 这里用 enable + restart 而非 enable --now：dpkg -i 阶段 dmidecode 可能尚未
            # 安装，apt 补齐依赖后会再次 configure，restart 可借此重跑采集，避免留下空结果。
            systemctl enable vdi-hw-info.service 2>/dev/null || true
            systemctl restart vdi-hw-info.service 2>/dev/null || true
        fi
        ;;
esac
exit 0
POSTINST
# 把 kiosk 用户名写入安装脚本（postinst 在目标机上生成运行时文件）
sed -i "s/@VDI_USER@/${VDI_USER}/g" "$PKG_DIR/DEBIAN/postinst"
chmod 755 "$PKG_DIR/DEBIAN/postinst"

# ---- 4. prerm 脚本（卸载前清理） ----
cat > "$PKG_DIR/DEBIAN/prerm" << 'PRERM'
#!/bin/sh
set -e

case "$1" in
    remove|purge)
        rm -f /etc/udev/rules.d/99-vdi-client-usb.rules
        rm -f /etc/udev/rules.d/99-vdi-client-camera.rules
        rm -f /etc/udev/rules.d/99-vdi-client-backlight.rules
        rm -f /etc/udev/rules.d/99-vdi-client-i2c.rules
        # postinst 生成的 USB 自动挂载运行时文件
        rm -f /etc/udev/rules.d/99-vdi-usb-automount.rules
        rm -f /etc/systemd/system/vdi-usb-mount@.service
        rm -f /usr/lib/vdi-client/vdi-usb-mount.sh
        rm -f /etc/polkit-1/rules.d/49-vdi-udisks.rules
        udevadm control --reload-rules 2>/dev/null || true

        # 停用 NTP 监听单元与硬件信息采集单元，并清理运行时文件与 timesyncd drop-in
        if command -v systemctl >/dev/null 2>&1; then
            systemctl disable --now vdi-ntp-apply.path 2>/dev/null || true
            systemctl disable --now vdi-hw-info.service 2>/dev/null || true
            systemctl stop 'vdi-usb-mount@*' 2>/dev/null || true
        fi
        rm -f /etc/systemd/timesyncd.conf.d/vdi.conf
        rm -rf /var/lib/vdi-client
        if command -v systemctl >/dev/null 2>&1; then
            systemctl daemon-reload 2>/dev/null || true
        fi
        ;;
esac
exit 0
PRERM
chmod 755 "$PKG_DIR/DEBIAN/prerm"

# ---- 5. 复制可执行文件 ----
echo "[1/4] 复制可执行文件..."
cp -a "$BUILD_DIR/VDIClient" "$PKG_DIR/usr/bin/vdi-client"
cp -a "$QF_DIR/build/qf-client" "$PKG_DIR/usr/bin/qf-client"

# ---- 6. 复制 QML 运行时文件 ----
echo "[2/4] 复制 QML 运行时文件..."
cp -a "$QF_DIR/build/MyTestApp/" "$PKG_DIR/usr/share/vdi-client/MyTestApp/"

# ---- 7. 复制 FreeRDP 自编译库 ----
echo "[3/4] 复制 FreeRDP 库..."
for lib in libfreerdp3.so.3.28.0 libfreerdp-client3.so.3.28.0 libwinpr3.so.3.28.0; do
    cp -a "$FREERDP_DIR/lib/$lib" "$PKG_DIR/usr/lib/vdi-client/$lib"
done
ln -sf libfreerdp3.so.3.28.0          "$PKG_DIR/usr/lib/vdi-client/libfreerdp3.so.3"
ln -sf libfreerdp-client3.so.3.28.0   "$PKG_DIR/usr/lib/vdi-client/libfreerdp-client3.so.3"
ln -sf libwinpr3.so.3.28.0            "$PKG_DIR/usr/lib/vdi-client/libwinpr3.so.3"
ln -sf libfreerdp3.so.3               "$PKG_DIR/usr/lib/vdi-client/libfreerdp3.so"
ln -sf libfreerdp-client3.so.3        "$PKG_DIR/usr/lib/vdi-client/libfreerdp-client3.so"
ln -sf libwinpr3.so.3                 "$PKG_DIR/usr/lib/vdi-client/libwinpr3.so"

# ---- 8. 图标 ----
echo "[4/4] 复制图标..."
if [ -f "$BASE_DIR/resources/logo.png" ]; then
    cp -a "$BASE_DIR/resources/logo.png" "$PKG_DIR/usr/share/icons/hicolor/256x256/apps/vdi-client.png"
    cp -a "$BASE_DIR/resources/logo.png" "$PKG_DIR/usr/share/vdi-client/logo.png"
fi

# ---- 10. desktop 文件（应用菜单入口） ----
cat > "$PKG_DIR/usr/share/applications/vdi-client.desktop" << DESKTOP
[Desktop Entry]
Name=VDI Client
Comment=VDI Remote Desktop Client
Exec=/usr/bin/vdi-client
Icon=vdi-client
Terminal=false
Type=Application
Categories=Network;RemoteAccess;
DESKTOP

# qf-client 是 VDIClient 拉起的 RDP 子进程，Wayland 下它的 app_id 来自
# QGuiApplication::setDesktopFileName("qf-client")，GNOME 记录"允许抑制快捷键"
# 的授权时按这个 app_id 匹配，因此必须随包安装。
# 注意：不能加 NoDisplay=true —— gnome-shell 用 g_app_info_should_show() 过滤应用，
# 带 NoDisplay 的 desktop 文件不会进入 app system，窗口会被当成 window-backed app，
# 于是授权永远存不下来、每次连接都弹"是否允许抑制快捷键"。
# Exec 指向的 /usr/bin/qf-client 也必须存在（GLib 会校验 Exec 能否在 PATH 找到）。
cat > "$PKG_DIR/usr/share/applications/qf-client.desktop" << DESKTOP
[Desktop Entry]
Name=VDI Client (RDP)
Comment=VDI Remote Desktop session window
Exec=/usr/bin/qf-client
Icon=vdi-client
Terminal=false
Type=Application
StartupWMClass=qf-client
Categories=Network;RemoteAccess;
DESKTOP

# ---- polkit 规则（关机 / 重启授权） ----
# cage kiosk 下 VDI 以普通用户运行，且进程属于 linger 的用户管理器（不属于任何
# logind 会话），默认 polkit 策略会落到 auth_admin_keep，导致关机/重启被拒。
# 这里显式放行 logind 的电源相关 action（仅本机会话），供 vdi-client 免密调用。
cat > "$PKG_DIR/usr/share/polkit-1/rules.d/49-vdi-power.rules" << 'POLKIT'
// 允许本地用户无需认证执行关机 / 重启（kiosk 瘦客户机）。
polkit.addRule(function(action, subject) {
    if (!subject.local)
        return polkit.Result.NOT_HANDLED;

    if (action.id == "org.freedesktop.login1.power-off" ||
        action.id == "org.freedesktop.login1.power-off-multiple-sessions" ||
        action.id == "org.freedesktop.login1.power-off-ignore-inhibit" ||
        action.id == "org.freedesktop.login1.reboot" ||
        action.id == "org.freedesktop.login1.reboot-multiple-sessions" ||
        action.id == "org.freedesktop.login1.reboot-ignore-inhibit") {
        return polkit.Result.YES;
    }
});
POLKIT
chmod 644 "$PKG_DIR/usr/share/polkit-1/rules.d/49-vdi-power.rules"

# ---- polkit 规则（网络设置授权） ----
# vdi.service 属于 linger 的用户管理器会话（manager 类型、无 seat），NM 自带的
# org.freedesktop.NetworkManager.rules 要求 subject.active，在该会话下不会命中，
# 而 settings.modify.system 的默认策略是 auth_admin_keep。这里无条件放行这两个
# action（单用途 kiosk 设备），使普通用户可免密读写系统网络连接。
cat > "$PKG_DIR/usr/share/polkit-1/rules.d/49-vdi-network.rules" << 'POLKIT'
// 允许修改 NetworkManager 系统连接与启停连接（kiosk 瘦客户机）。
polkit.addRule(function(action, subject) {
    if (action.id == "org.freedesktop.NetworkManager.settings.modify.system" ||
        action.id == "org.freedesktop.NetworkManager.network-control") {
        return polkit.Result.YES;
    }
});
POLKIT
chmod 644 "$PKG_DIR/usr/share/polkit-1/rules.d/49-vdi-network.rules"

# ---- polkit 规则（SSH 服务启停授权） ----
# 同上：vdi.service 属于 linger 的用户管理器会话，systemd 自带的
# org.freedesktop.systemd1.policy 默认策略为 auth_admin_keep，普通用户无法
# 免密 enable/disable 或启停 ssh.service。这里放行 unit 与 unit-file 管理。
cat > "$PKG_DIR/usr/share/polkit-1/rules.d/49-vdi-ssh.rules" << 'POLKIT'
// 允许普通用户启停 / 设置开机自启 systemd 服务（kiosk 瘦客户机，用于 SSH）。
polkit.addRule(function(action, subject) {
    if (action.id == "org.freedesktop.systemd1.manage-units" ||
        action.id == "org.freedesktop.systemd1.manage-unit-files") {
        return polkit.Result.YES;
    }
});
POLKIT
chmod 644 "$PKG_DIR/usr/share/polkit-1/rules.d/49-vdi-ssh.rules"

# ---- polkit 规则（时区 / 时间 / NTP 授权） ----
# timedatectl 经 D-Bus 调 systemd-timedated，其自带策略默认 auth_admin_keep，
# 普通用户无法改时区 / 时间 / NTP。这里放行 timedate1 的四个 action。
cat > "$PKG_DIR/usr/share/polkit-1/rules.d/49-vdi-time.rules" << 'POLKIT'
// 允许普通用户设置时区、日期时间与 NTP（kiosk 瘦客户机）。
polkit.addRule(function(action, subject) {
    if (action.id == "org.freedesktop.timedate1.set-timezone" ||
        action.id == "org.freedesktop.timedate1.set-time" ||
        action.id == "org.freedesktop.timedate1.set-ntp" ||
        action.id == "org.freedesktop.timedate1.set-local-rtc") {
        return polkit.Result.YES;
    }
});
POLKIT
chmod 644 "$PKG_DIR/usr/share/polkit-1/rules.d/49-vdi-time.rules"

# ---- 自定义 NTP 服务器：root .path + oneshot ----
# timedatectl / polkit 只能改时区/时间/NTP 开关，覆盖不到"配置 NTP 服务器地址"，
# 客户端也没有写 /etc 的权限。这里随包安装一个 root 的 systemd .path 单元，监听
# 客户端（普通用户）写入的请求文件，变化时由 oneshot 校验并落盘到 timesyncd 的
# drop-in，再重启服务。客户端与 root 之间只交换一个地址字符串，无需 sudo。
cat > "$PKG_DIR/usr/lib/vdi-client/vdi-apply-ntp.sh" << 'NTPSCRIPT'
#!/bin/sh
# 由 vdi-ntp-apply.path 以 root 触发：把客户端写入的 NTP 服务器地址落到
# timesyncd 的 drop-in，并在服务运行时重启以生效。
set -eu

req=/var/lib/vdi-client/ntp-server
out=/etc/systemd/timesyncd.conf.d/vdi.conf

server=$(head -n1 "$req" 2>/dev/null | tr -d '[:space:]')
current=$(sed -n 's/^NTP=//p' "$out" 2>/dev/null | head -n1)

# 没变化就不做事，避免无谓重启
if [ "$server" = "$current" ]; then
    exit 0
fi

mkdir -p /etc/systemd/timesyncd.conf.d

if [ -z "$server" ]; then
    # 留空 = 回到系统默认（Debian pool）
    rm -f "$out"
else
    # 白名单校验，防止把非法内容写进 timesyncd 配置
    case "$server" in
        *[!A-Za-z0-9._:-]*) echo "invalid ntp server: $server" >&2; exit 2 ;;
    esac
    printf '[Time]\nNTP=%s\nFallbackNTP=0.debian.pool.ntp.org 1.debian.pool.ntp.org 2.debian.pool.ntp.org 3.debian.pool.ntp.org\n' \
        "$server" > "$out"
    chmod 644 "$out"
fi

# NTP 未启用时服务未运行，try-restart 不报错；开启后自会读取新配置
systemctl try-restart systemd-timesyncd.service 2>/dev/null || true
NTPSCRIPT
chmod 755 "$PKG_DIR/usr/lib/vdi-client/vdi-apply-ntp.sh"

cat > "$PKG_DIR/usr/lib/systemd/system/vdi-ntp-apply.service" << 'NTPUNIT'
[Unit]
Description=Apply VDI Client custom NTP server
After=systemd-timesyncd.service

[Service]
Type=oneshot
ExecStart=/usr/lib/vdi-client/vdi-apply-ntp.sh
NTPUNIT

cat > "$PKG_DIR/usr/lib/systemd/system/vdi-ntp-apply.path" << 'NTPPATH'
[Unit]
Description=Watch VDI Client NTP server request file

[Path]
PathChanged=/var/lib/vdi-client/ntp-server
PathModified=/var/lib/vdi-client/ntp-server

[Install]
WantedBy=paths.target
NTPPATH

# ---- 硬件信息采集：内存类型（root 读 SMBIOS） ----
# 内存的 DDR 代际只存在于 SMBIOS/DMI 中，读取需要 root（dmidecode 或
# /sys/firmware/dmi/tables/DMI 均为 root 独占），普通用户无从获取。
# 这里随包安装一个 root oneshot 单元，开机采集一次并写入普通用户可读的文件。
# 无 SMBIOS 的机器（如 ARM 嵌入式）采集结果为空，客户端只显示容量。
cat > "$PKG_DIR/usr/lib/vdi-client/vdi-collect-hw.sh" << 'HWSCRIPT'
#!/bin/sh
# 由 vdi-hw-info.service 以 root 执行：把内存类型写入 /var/lib/vdi-client/memory-type
set -eu

out=/var/lib/vdi-client/memory-type
install -d -m 0755 /var/lib/vdi-client

# 从 dmidecode 的 Memory Device 条目里取第一个已安装内存的 Type（DDR3/DDR4/LPDDR5…）
memtype=$(dmidecode -t memory 2>/dev/null \
    | sed -n 's/^[[:space:]]*Type:[[:space:]]*//p' \
    | grep -E '^(DDR|LPDDR|SDRAM)' | head -n1 || true)

printf '%s' "$memtype" > "$out"
chmod 644 "$out"
HWSCRIPT
chmod 755 "$PKG_DIR/usr/lib/vdi-client/vdi-collect-hw.sh"

cat > "$PKG_DIR/usr/lib/systemd/system/vdi-hw-info.service" << 'HWUNIT'
[Unit]
Description=Collect VDI Client hardware info

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/lib/vdi-client/vdi-collect-hw.sh

[Install]
WantedBy=multi-user.target
HWUNIT

# ---- USB 存储自动挂载（供 rdpdr 磁盘重定向） ----
# 说明：cage 只是 kiosk 合成器，Debian 最小化镜像没有 udisks2/gvfs 自动挂载。
# rdpdr 只重定向“已经挂载”的介质（/media、/run/media、/mnt 下的块设备），
# 因此需要在目标机上用 udev 触发 oneshot 单元，以 kiosk 用户身份调 udisks2 挂载。
# 这 4 个运行时文件由 postinst 在安装时生成（不随包分发），内容见上面的 postinst。

# ---- 9. 修改 RUNPATH 并构建 .deb ----
echo ""
echo "=== 修改库搜索路径 ==="
# qf-client 的 RUNPATH 指向开发路径，打包后需要改为 \$ORIGIN/../lib
# 但 deb 安装后库在 /usr/lib/vdi-client/，可执行文件在 /usr/bin/
# 所以需要设置 LD_LIBRARY_PATH 或修改 RUNPATH
# 方案：用 chrpath 修改 qf-client 的 RUNPATH
if command -v chrpath &>/dev/null; then
    chrpath -r '$ORIGIN/../lib/vdi-client' "$PKG_DIR/usr/bin/qf-client" 2>/dev/null || true
    chrpath -r '$ORIGIN/../lib/vdi-client' "$PKG_DIR/usr/bin/vdi-client" 2>/dev/null || true
fi

# 创建启动器包装脚本（设置 LD_LIBRARY_PATH）
mv "$PKG_DIR/usr/bin/vdi-client" "$PKG_DIR/usr/bin/vdi-client.bin"
cat > "$PKG_DIR/usr/bin/vdi-client" << WRAPPER
#!/bin/sh
export LD_LIBRARY_PATH="/usr/lib/vdi-client\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
exec /usr/bin/vdi-client.bin "\$@"
WRAPPER
chmod +x "$PKG_DIR/usr/bin/vdi-client"

# 同样的包装脚本给 qf-client
mv "$PKG_DIR/usr/bin/qf-client" "$PKG_DIR/usr/bin/qf-client.bin"
cat > "$PKG_DIR/usr/bin/qf-client" << WRAPPER
#!/bin/sh
export LD_LIBRARY_PATH="/usr/lib/vdi-client\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
exec /usr/bin/qf-client.bin "\$@"
WRAPPER
chmod +x "$PKG_DIR/usr/bin/qf-client"

# ---- 10. 构建 .deb ----
echo ""
echo "=== 构建 DEB 包 ==="
dpkg-deb --root-owner-group --build "$PKG_DIR" "$BASE_DIR/${DEB_NAME}"

echo ""
echo "完成: $BASE_DIR/${DEB_NAME}"
ls -lh "$BASE_DIR/${DEB_NAME}"

echo ""
echo "=== 安装方法 ==="
echo "  sudo dpkg -i ${DEB_NAME}"
echo "  sudo apt install -f  # 补齐依赖"
echo ""
echo "=== 卸载方法 ==="
echo "  sudo dpkg -r ${PKG_NAME}"
