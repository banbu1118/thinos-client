#include "loginwindow.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QMessageBox>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QIcon>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QDebug>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStorageInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QOverload>
#include <QScreen>
#include <QRegularExpression>
#include <QRadioButton>
#include <QComboBox>
#include <QDialog>
#include <QSlider>
#include <QTimer>
#include <QDateEdit>
#include <QTimeEdit>
#include <QTimeZone>
#include <QDateTime>
#include <QCompleter>
#include <QPainter>
#include <QPixmap>
#include <QFont>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusError>
#include <QHostAddress>
#include <QAbstractSocket>
#include <QIntValidator>
#include <QPlainTextEdit>
#include <QTextCursor>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include <QSignalBlocker>
#include <csignal>
#include <thread>

namespace {
// 将 emoji 字形渲染为居中图标：不同 emoji 作为按钮文本时因字体回退基线不同会
// 产生垂直错位，统一转为图标后由 QPushButton 精确垂直居中，保证按钮间水平对齐。
// dy 为逻辑像素垂直偏移（正值向下），用于校正个别字形自身的视觉重心偏差。
QIcon emojiIcon(const QString &glyph, int size = 24, qreal dy = 0.0)
{
    const qreal dpr = qApp ? qApp->devicePixelRatio() : 1.0;
    const int px = qRound(size * dpr);
    QPixmap glyphPm(px, px);
    glyphPm.setDevicePixelRatio(dpr);
    glyphPm.fill(Qt::transparent);
    QPainter glyphPainter(&glyphPm);
    glyphPainter.setRenderHint(QPainter::Antialiasing);
    QFont font(QStringLiteral("Noto Color Emoji"));
    font.setPixelSize(px);
    glyphPainter.setFont(font);
    glyphPainter.drawText(glyphPm.rect(), Qt::AlignCenter, glyph);
    glyphPainter.end();

    const int off = qRound(dy * dpr);
    if (off == 0)
        return QIcon(glyphPm);

    // 将字形整体平移 off 像素（顶部留白、底部裁同等像素），修正视觉重心
    QPixmap result(px, px);
    result.setDevicePixelRatio(dpr);
    result.fill(Qt::transparent);
    QPainter resultPainter(&result);
    resultPainter.drawPixmap(0, off, glyphPm);
    resultPainter.end();
    return QIcon(result);
}

// ---------- 网络设置辅助（基于 NetworkManager / nmcli） ----------

// 同步执行命令，成功（正常退出且退出码为 0）返回 true
bool runCommand(const QString &program, const QStringList &args, QString *out, QString *errOut,
                const QProcessEnvironment &env = QProcessEnvironment())
{
    QProcess proc;
    if (!env.isEmpty())
        proc.setProcessEnvironment(env);
    proc.start(program, args);
    if (!proc.waitForStarted(3000))
        return false;
    if (!proc.waitForFinished(10000)) {
        proc.kill();
        proc.waitForFinished(1000);
        return false;
    }
    if (out)
        *out = QString::fromUtf8(proc.readAllStandardOutput());
    if (errOut)
        *errOut = QString::fromUtf8(proc.readAllStandardError());
    return proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
}

// 有线物理网卡判定：有 /sys/class/net/<if>/device（PCI/USB 设备）且没有 wireless 子目录。
// 不看链路状态——没插网线的网卡同样是待配置对象。
bool isWiredPhysicalDevice(const QString &ifname)
{
    const QString base = QStringLiteral("/sys/class/net/") + ifname;
    return QFile::exists(base + QStringLiteral("/device"))
        && !QFile::exists(base + QStringLiteral("/wireless"));
}

// 枚举有线物理网卡，按名称排序保证顺序稳定可复现
QStringList listWiredDevices()
{
    QStringList devices;
    const QDir netDir(QStringLiteral("/sys/class/net"));
    const QStringList names = netDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &name : names) {
        if (isWiredPhysicalDevice(name))
            devices << name;
    }
    devices.sort();
    return devices;
}

// 默认路由出口接口名：/proc/net/route 中 Destination 为 00000000 的那条记录
QString defaultRouteIface()
{
    QFile file(QStringLiteral("/proc/net/route"));
    if (!file.open(QIODevice::ReadOnly))
        return QString();

    const QStringList lines = QString::fromLatin1(file.readAll()).split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        const QStringList fields =
            line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
        if (fields.size() >= 2 && fields.at(1) == QLatin1String("00000000"))
            return fields.at(0);
    }
    return QString();
}

// 解析 nmcli "-m multiline" 输出（每行形如 "字段名: 值"，值为 "--" 表示未设置）
QMap<QString, QString> parseMultilineOutput(const QString &text)
{
    QMap<QString, QString> values;
    const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        const int sep = line.indexOf(QLatin1Char(':'));
        if (sep <= 0)
            continue;
        const QString value = line.mid(sep + 1).trimmed();
        values.insert(line.left(sep).trimmed(),
                      value == QLatin1String("--") ? QString() : value);
    }
    return values;
}

// 一次读取某连接的全部属性（multiline）。同一连接的"绑定网卡判定"与
// "静态 IPv4 回显"都只依赖这一份结果，避免为同一个连接重复起 nmcli。
QMap<QString, QString> readConnectionFields(const QString &connection)
{
    QMap<QString, QString> values;
    if (connection.isEmpty())
        return values;

    QString out;
    if (!runCommand(QStringLiteral("nmcli"),
                    {QStringLiteral("-m"), QStringLiteral("multiline"),
                     QStringLiteral("connection"), QStringLiteral("show"), connection},
                    &out, nullptr))
        return values;

    return parseMultilineOutput(out);
}

// 该网卡对应的以太网连接：连接名 + 该连接的全部属性。
// 优先"绑定到该设备"的专属连接；仅有一张网卡时才允许回退到未绑定设备
// （interface-name 为空）的通配连接。整轮只查一次连接列表，且每个候选连接
// 只查一次属性（这份属性同时供静态 IPv4 回显复用）。
struct EthernetConnection
{
    QString name;
    QMap<QString, QString> fields;
};

EthernetConnection resolveEthernetConnection(const QString &device, int deviceCount)
{
    EthernetConnection result;

    QString out;
    if (!runCommand(QStringLiteral("nmcli"),
                    {QStringLiteral("-t"), QStringLiteral("-f"), QStringLiteral("NAME,TYPE"),
                     QStringLiteral("connection"), QStringLiteral("show")},
                    &out, nullptr))
        return result;

    EthernetConnection wildcard;
    const QStringList lines = out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        const int sep = line.lastIndexOf(QLatin1Char(':'));
        if (sep <= 0 || line.mid(sep + 1) != QLatin1String("802-3-ethernet"))
            continue;

        const QString name = line.left(sep);
        const QMap<QString, QString> fields = readConnectionFields(name);
        const QString boundTo =
            fields.value(QStringLiteral("connection.interface-name")).trimmed();

        if (boundTo == device) {
            result.name = name;
            result.fields = fields;
            return result;
        }
        if (boundTo.isEmpty() && wildcard.name.isEmpty()) {
            wildcard.name = name;
            wildcard.fields = fields;
        }
    }

    return deviceCount == 1 ? wildcard : result;
}

// 为网卡新建专属连接（不改动可能被其它网卡共用的通配连接）
QString createDeviceConnection(const QString &device, QString *errorOut)
{
    const QString name = QStringLiteral("vdi-") + device;
    QString out, err;
    if (!runCommand(QStringLiteral("nmcli"),
                    {QStringLiteral("connection"), QStringLiteral("add"),
                     QStringLiteral("type"), QStringLiteral("ethernet"),
                     QStringLiteral("ifname"), device,
                     QStringLiteral("con-name"), name},
                    &out, &err)) {
        if (errorOut)
            *errorOut = (err.isEmpty() ? out : err).trimmed();
        return QString();
    }
    return name;
}

// 某连接的 IPv4 配置快照
struct Ipv4Config
{
    bool dhcp = true;
    QString address; // 不含前缀长度
    QString prefix;  // 前缀长度，如 24
    QString gateway;
    QString dns;     // 逗号分隔的多个 DNS
};

// 从连接属性中取出静态 IPv4 配置
Ipv4Config ipv4ConfigFromFields(const QMap<QString, QString> &values)
{
    Ipv4Config config;
    config.dhcp = values.value(QStringLiteral("ipv4.method")) != QLatin1String("manual");
    config.gateway = values.value(QStringLiteral("ipv4.gateway"));
    config.dns = values.value(QStringLiteral("ipv4.dns"));

    // ipv4.addresses 形如 "192.168.1.70/24"，多地址取第一条
    const QString first =
        values.value(QStringLiteral("ipv4.addresses")).section(QLatin1Char(','), 0, 0).trimmed();
    const int slash = first.indexOf(QLatin1Char('/'));
    if (slash >= 0) {
        config.address = first.left(slash);
        config.prefix = first.mid(slash + 1);
    } else {
        config.address = first;
    }
    return config;
}

// 前缀长度转点分十进制掩码，如 24 -> "255.255.255.0"
QString prefixToMask(int bits)
{
    bits = qBound(0, bits, 32);
    const quint32 mask = (bits == 0) ? 0u : (~0u << (32 - bits));
    return QStringLiteral("%1.%2.%3.%4")
        .arg((mask >> 24) & 0xFF)
        .arg((mask >> 16) & 0xFF)
        .arg((mask >> 8) & 0xFF)
        .arg(mask & 0xFF);
}

// 静态 IP 轻量校验：通过返回空，否则返回对应的翻译 key
QString validateStaticIpv4(const QString &address, const QString &prefix,
                           const QString &gateway, const QString &dns)
{
    QHostAddress addr;
    if (address.isEmpty() || !addr.setAddress(address)
        || addr.protocol() != QAbstractSocket::IPv4Protocol)
        return QStringLiteral("invalid_ip");

    QHostAddress gw;
    if (gateway.isEmpty() || !gw.setAddress(gateway)
        || gw.protocol() != QAbstractSocket::IPv4Protocol)
        return QStringLiteral("invalid_gateway");

    const QStringList servers = dns.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString &server : servers) {
        QHostAddress dnsAddr;
        if (!dnsAddr.setAddress(server.trimmed())
            || dnsAddr.protocol() != QAbstractSocket::IPv4Protocol)
            return QStringLiteral("invalid_dns");
    }

    // 网关与 IP 不在同一网段必然不通
    const int bits = qBound(1, prefix.toInt(), 32);
    const quint32 mask = (bits == 32) ? 0xFFFFFFFFu : (~0u << (32 - bits));
    if ((addr.toIPv4Address() & mask) != (gw.toIPv4Address() & mask))
        return QStringLiteral("gateway_not_in_subnet");

    return QString();
}

// 写入 IPv4 配置并激活；失败时把 nmcli 的报错带回 errorOut
bool applyIpv4Config(const QString &connection, const Ipv4Config &config, QString *errorOut)
{
    auto failWith = [errorOut](const QString &out, const QString &err) {
        if (errorOut)
            *errorOut = (err.isEmpty() ? out : err).trimmed();
        return false;
    };

    QString out, err;
    if (config.dhcp) {
        if (!runCommand(QStringLiteral("nmcli"),
                        {QStringLiteral("connection"), QStringLiteral("modify"), connection,
                         QStringLiteral("ipv4.method"), QStringLiteral("auto")},
                        &out, &err))
            return failWith(out, err);

        // 必须清掉旧的静态值，否则 DNS 会混进 DHCP 的结果里。
        // 注意：不能用 "-ipv4.addresses -ipv4.gateway" 这种删除写法，nmcli 会把
        // 后一个属性名当成前一个属性要删除的值而报错；用空值清空才可靠。
        if (!runCommand(QStringLiteral("nmcli"),
                        {QStringLiteral("connection"), QStringLiteral("modify"), connection,
                         QStringLiteral("ipv4.addresses"), QString(),
                         QStringLiteral("ipv4.gateway"), QString(),
                         QStringLiteral("ipv4.dns"), QString()},
                        &out, &err))
            return failWith(out, err);
    } else {
        QStringList args = {QStringLiteral("connection"), QStringLiteral("modify"), connection,
                            QStringLiteral("ipv4.method"), QStringLiteral("manual"),
                            QStringLiteral("ipv4.addresses"),
                            config.address + QLatin1Char('/') + config.prefix,
                            QStringLiteral("ipv4.gateway"), config.gateway,
                            QStringLiteral("ipv4.dns"), config.dns};

        if (!runCommand(QStringLiteral("nmcli"), args, &out, &err))
            return failWith(out, err);
    }

    if (!runCommand(QStringLiteral("nmcli"),
                    {QStringLiteral("connection"), QStringLiteral("up"), connection},
                    &out, &err))
        return failWith(out, err);
    return true;
}

// 网卡当前运行状态快照：激活的连接名 + 实际生效（live）的 IPv4 配置。
// 一次 nmcli device show 同时取回两者，避免为同一张网卡重复起进程。
struct DeviceLiveState
{
    QString activeConnection;
    Ipv4Config liveIpv4;
};

DeviceLiveState readDeviceLiveState(const QString &device)
{
    DeviceLiveState state;
    if (device.isEmpty())
        return state;

    QString out;
    if (!runCommand(QStringLiteral("nmcli"),
                    {QStringLiteral("-m"), QStringLiteral("multiline"),
                     QStringLiteral("-f"),
                     QStringLiteral("GENERAL.CONNECTION,IP4.ADDRESS,IP4.GATEWAY,IP4.DNS"),
                     QStringLiteral("device"), QStringLiteral("show"), device},
                    &out, nullptr))
        return state;

    const QMap<QString, QString> values = parseMultilineOutput(out);
    state.activeConnection = values.value(QStringLiteral("GENERAL.CONNECTION"));

    // IP4.ADDRESS[1] 形如 "192.168.1.111/24"，未获取到地址时该键不存在
    const QString first = values.value(QStringLiteral("IP4.ADDRESS[1]"));
    const int slash = first.indexOf(QLatin1Char('/'));
    if (slash >= 0) {
        state.liveIpv4.address = first.left(slash);
        state.liveIpv4.prefix = first.mid(slash + 1);
    } else {
        state.liveIpv4.address = first;
    }
    state.liveIpv4.gateway = values.value(QStringLiteral("IP4.GATEWAY"));

    // IP4.DNS[1] / IP4.DNS[2] ... 多个 DNS 用逗号拼接
    QStringList dnsList;
    for (auto it = values.constBegin(); it != values.constEnd(); ++it) {
        if (it.key().startsWith(QStringLiteral("IP4.DNS[")) && !it.value().isEmpty())
            dnsList << it.value();
    }
    state.liveIpv4.dns = dnsList.join(QStringLiteral(", "));

    return state;
}

// Debian 上 SSH 服务单元是 ssh.service（sshd.service 只是它的别名）
const char *const kSshUnit = "ssh.service";

// Debian 的 ssh 同时带 SysV 脚本（/etc/init.d/ssh），systemctl enable/disable 会顺带
// 调用 systemd-sysv-install -> update-rc.d 去同步 rc 链接，这一步需要 root 权限，
// 非 root 运行会 "update-rc.d: error: Permission denied" 并让整条命令失败。
// SYSTEMCTL_SKIP_SYSV=1 让 systemctl 跳过该同步；systemd 侧的 enable/disable 与
// 启停仍照常走 D-Bus，由 polkit 规则 49-vdi-ssh.rules 放行。
QProcessEnvironment sshSystemctlEnv()
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("SYSTEMCTL_SKIP_SYSV"), QStringLiteral("1"));
    return env;
}

// SSH 服务是否已开机自启
bool isSshServiceEnabled()
{
    QString out;
    if (!runCommand(QStringLiteral("systemctl"),
                    {QStringLiteral("is-enabled"), QLatin1String(kSshUnit)}, &out, nullptr,
                    sshSystemctlEnv()))
        return false;
    return out.trimmed().startsWith(QLatin1String("enabled"));
}

// 启用/停用 SSH 服务：立即生效并同时写入开机自启。
// 非 root 运行，权限由随包安装的 polkit 规则 49-vdi-ssh.rules 放行。
bool setSshServiceEnabled(bool enabled, QString *errorOut)
{
    const QString verb = enabled ? QStringLiteral("enable") : QStringLiteral("disable");
    QString out, err;
    if (runCommand(QStringLiteral("systemctl"),
                   {verb, QStringLiteral("--now"), QLatin1String(kSshUnit)}, &out, &err,
                   sshSystemctlEnv()))
        return true;
    if (errorOut)
        *errorOut = (err.isEmpty() ? out : err).trimmed();
    return false;
}

// ---------- 分辨率辅助（基于 cage + wlr-randr） ----------
// cage 只在输出上使用 preferred mode，自身没有分辨率参数（cage 0.2.0 仅 -d/-m/-s/-v），
// 所以改分辨率要经 wlr-output-management-unstable-v1 协议，用 wlr-randr 落地。

struct OutputMode
{
    QString size;            // "1920x1080"，直接作为 wlr-randr --mode 的参数
    QString label;           // "1920 x 1080"，界面显示用
    bool preferred = false;  // 显示器首选模式
    bool current = false;    // 当前生效模式
};

struct OutputInfo
{
    QString name;
    QString transform;  // Transform: normal / 90 / 180 / 270 / flipped...
    QList<OutputMode> modes;
};

// 解析 `wlr-randr` 无参输出。格式：输出名顶格，属性行缩进，模式行形如
//   Virtual-1 "Red Hat, Inc. QEMU Monitor (Virtual-1)"
//     Enabled: yes
//     Modes:
//       1280x800 px, 74.994003 Hz (preferred, current)
//       1920x1080 px, 60.000000 Hz
QList<OutputInfo> parseWlrRandrOutput(const QString &text)
{
    static const QRegularExpression modeRe(QStringLiteral("^\\s+(\\d+)x(\\d+)\\s+px,"));

    QList<OutputInfo> outputs;
    bool inModes = false;
    const QStringList lines = text.split(QLatin1Char('\n'));

    for (const QString &line : lines) {
        if (line.isEmpty())
            continue;

        // 顶格行即新的输出段落，第一个词是输出名
        if (!line.at(0).isSpace()) {
            OutputInfo info;
            info.name = line.section(QLatin1Char(' '), 0, 0);
            if (!info.name.isEmpty())
                outputs.append(info);
            inModes = false;
            continue;
        }

        if (outputs.isEmpty())
            continue;

        const QString trimmed = line.trimmed();
        if (trimmed == QLatin1String("Modes:")) {
            inModes = true;
            continue;
        }
        if (trimmed.startsWith(QLatin1String("Transform:"))) {
            outputs.last().transform =
                trimmed.mid(QLatin1String("Transform:").size()).trimmed();
            inModes = false;
            continue;
        }
        if (!inModes)
            continue;

        const QRegularExpressionMatch match = modeRe.match(line);
        if (!match.hasMatch()) {
            // 模式列表结束（后续是 Position / Transform / Scale 等属性行）
            inModes = false;
            continue;
        }

        OutputMode mode;
        mode.size = match.captured(1) + QLatin1Char('x') + match.captured(2);
        mode.label = match.captured(1) + QStringLiteral(" x ") + match.captured(2);

        // 行尾括号里是逗号分隔的标记，如 "(preferred, current)"
        const int open = trimmed.indexOf(QLatin1Char('('));
        const int close = trimmed.lastIndexOf(QLatin1Char(')'));
        if (open >= 0 && close > open) {
            const QStringList flags =
                trimmed.mid(open + 1, close - open - 1).split(QStringLiteral(", "));
            mode.preferred = flags.contains(QStringLiteral("preferred"));
            mode.current = flags.contains(QStringLiteral("current"));
        }
        outputs.last().modes.append(mode);
    }
    return outputs;
}

// 读取当前所有输出；wlr-randr 不可用（未装 / 合成器不支持该协议）时返回空
QList<OutputInfo> readOutputs()
{
    QString out;
    if (!runCommand(QStringLiteral("wlr-randr"), {}, &out, nullptr))
        return {};
    return parseWlrRandrOutput(out);
}

// 一次调用同时下发分辨率与旋转；两项都为空表示无需改动。
// wlr-randr 由 cage 的客户端进程直接调用，WAYLAND_DISPLAY / XDG_RUNTIME_DIR 从当前进程继承。
// 合并成一次调用，避免先切模式再转屏造成两次重排。
bool applyOutputConfig(const QString &output, const QString &mode, const QString &transform,
                       QString *errorOut)
{
    QStringList args{QStringLiteral("--output"), output};
    if (!mode.isEmpty())
        args << QStringLiteral("--mode") << mode;
    if (!transform.isEmpty())
        args << QStringLiteral("--transform") << transform;
    if (args.size() == 2)
        return true;

    QString out, err;
    if (runCommand(QStringLiteral("wlr-randr"), args, &out, &err))
        return true;
    if (errorOut)
        *errorOut = (err.isEmpty() ? out : err).trimmed();
    return false;
}

// 分辨率与旋转都只存在 cage 进程内存里，cage 退出即失效，重启后回到 EDID 的
// preferred mode，所以由客户端把用户的选择记下来、开机重新套用一遍。
const char *const kDisplayResolutionKey = "displayResolution";
const char *const kDisplayTransformKey = "displayTransform";
// 亮度、音量、麦克风虽然各自设备层多数会记住，但并非所有机型都可靠，
// 统一由客户端记下用户的选择并在开机时重放，保证行为一致。
const char *const kDisplayBrightnessKey = "displayBrightness";
const char *const kAudioVolumeKey = "audioVolume";
const char *const kAudioVolumeMutedKey = "audioVolumeMuted";
const char *const kAudioMicKey = "audioMic";
const char *const kAudioMicMutedKey = "audioMicMuted";

QString savedSettingValue(const char *key)
{
    return QSettings("VDIClient", "Login").value(key).toString();
}

void saveSettingValue(const char *key, const QString &value)
{
    QSettings("VDIClient", "Login").setValue(key, value);
}

// 取当前正在驱动的输出：优先带 current 标记的那个，否则退化为第一个有模式的输出
OutputInfo currentOutput(const QList<OutputInfo> &outputs)
{
    for (const OutputInfo &output : outputs) {
        for (const OutputMode &mode : output.modes) {
            if (mode.current)
                return output;
        }
    }
    if (!outputs.isEmpty() && !outputs.first().modes.isEmpty())
        return outputs.first();
    return {};
}

// 当前生效的模式尺寸；没有 current 标记时返回空
QString currentModeSize(const OutputInfo &output)
{
    for (const OutputMode &mode : output.modes) {
        if (mode.current)
            return mode.size;
    }
    return {};
}

// 开机套用上次的分辨率与旋转；取不到输出或套用失败都静默跳过，不打断启动流程
void restoreDisplayConfig()
{
    const QString mode = savedSettingValue(kDisplayResolutionKey);
    const QString transform = savedSettingValue(kDisplayTransformKey);
    if (mode.isEmpty() && transform.isEmpty())
        return;

    const OutputInfo output = currentOutput(readOutputs());
    if (output.name.isEmpty())
        return;

    // 两项都已经生效就不用再下发
    if ((mode.isEmpty() || mode == currentModeSize(output))
        && (transform.isEmpty() || transform == output.transform))
        return;

    applyOutputConfig(output.name, mode, transform, nullptr);
}

// ===== 亮度后端 =====
// 内置屏走 sysfs 背光（brightnessctl），外接屏走 DDC/CI（ddcutil）。
// 两类都支持：探测到什么就把什么纳入目标，界面同一个滑块一起下发。
struct BrightnessTarget
{
    enum Kind { Backlight, Ddc };
    Kind kind = Backlight;
    int display = 0;    // Ddc: ddcutil 的 --display 编号
    int maxValue = 100; // 原始值上限，用于百分比换算
};

// 内置屏当前亮度百分比：brightnessctl get / max。读不到返回 -1
int readBacklightPercent()
{
    QString out;
    if (!runCommand(QStringLiteral("brightnessctl"), {QStringLiteral("get")}, &out, nullptr))
        return -1;

    bool ok = false;
    const int current = out.trimmed().toInt(&ok);
    if (!ok)
        return -1;

    if (!runCommand(QStringLiteral("brightnessctl"), {QStringLiteral("max")}, &out, nullptr))
        return -1;
    const int maximum = out.trimmed().toInt(&ok);
    if (!ok || maximum <= 0)
        return -1;

    return qRound(current * 100.0 / maximum);
}

// 解析 ddcutil --brief 的 "VCP 10 C <current> <max>"，成功时回填当前值与上限
bool parseVcpBrightness(const QString &out, int *current, int *maximum)
{
    const QStringList parts =
        out.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    if (parts.size() < 5 || parts.at(0) != QLatin1String("VCP"))
        return false;

    bool ok = false;
    const int cur = parts.at(3).toInt(&ok);
    if (!ok)
        return false;
    const int max = parts.at(4).toInt(&ok);
    if (!ok || max <= 0)
        return false;

    if (current)
        *current = cur;
    if (maximum)
        *maximum = max;
    return true;
}

// 是否存在已连接的外接显示输出（排除 eDP/LVDS/DSI 等内建屏）。
// 用于决定是否值得探测 DDC/CI：没有外接屏时，ddcutil 会在不支持 DDC 的
// i2c 总线上反复重试直到超时（单次约 1.8 秒），必须整条跳过。
bool hasConnectedExternalOutput()
{
    const QDir drmDir(QStringLiteral("/sys/class/drm"));
    const QStringList entries =
        drmDir.entryList({QStringLiteral("card*-*")}, QDir::AllEntries | QDir::System);
    for (const QString &entry : entries) {
        // 条目形如 card0-DP-1 / card0-eDP-1 / card0-HDMI-A-1
        const int dash = entry.indexOf(QLatin1Char('-'));
        if (dash < 0)
            continue;
        const QString connector = entry.mid(dash + 1);
        if (connector.startsWith(QLatin1String("eDP"), Qt::CaseInsensitive)
            || connector.startsWith(QLatin1String("LVDS"), Qt::CaseInsensitive)
            || connector.startsWith(QLatin1String("DSI"), Qt::CaseInsensitive)
            || connector.startsWith(QLatin1String("Writeback"), Qt::CaseInsensitive))
            continue;

        QFile statusFile(drmDir.filePath(entry + QStringLiteral("/status")));
        if (!statusFile.open(QIODevice::ReadOnly))
            continue;
        if (statusFile.readAll().trimmed() == QByteArrayLiteral("connected"))
            return true;
    }
    return false;
}

// 探测可调亮度的目标；顺带回填用于界面回显的当前百分比（读不到为 -1）
QList<BrightnessTarget> detectBrightnessTargets(int *currentPercent)
{
    if (currentPercent)
        *currentPercent = -1;

    QList<BrightnessTarget> targets;

    // 1) sysfs 背光（内置屏）：brightnessctl --list 有输出即说明存在背光设备
    QString out;
    if (runCommand(QStringLiteral("brightnessctl"), {QStringLiteral("--list")}, &out, nullptr)
        && !out.trimmed().isEmpty()) {
        BrightnessTarget target;
        target.kind = BrightnessTarget::Backlight;
        targets.append(target);
        if (currentPercent)
            *currentPercent = readBacklightPercent();
    }

    // 2) DDC/CI（外接屏）：没有 /dev/i2c-* 说明 i2c-dev 未加载；没有任何
    //    已连接的外接输出时也无探测价值，两种情况都直接跳过。
    //    --maxtries 1,1 避免 ddcutil 对无响应的 i2c 地址反复重试
    //    （默认 3,3 会让单次探测拖到将近 2 秒）
    const QDir devDir(QStringLiteral("/dev"));
    if (!devDir.entryList({QStringLiteral("i2c-*")}, QDir::System).isEmpty()
        && hasConnectedExternalOutput()
        && runCommand(QStringLiteral("ddcutil"),
                      {QStringLiteral("detect"), QStringLiteral("--brief"),
                       QStringLiteral("--maxtries"), QStringLiteral("1,1")},
                      &out, nullptr)) {
        const QRegularExpression displayRe(QStringLiteral("^Display\\s+(\\d+)"),
                                          QRegularExpression::MultilineOption);
        QRegularExpressionMatchIterator it = displayRe.globalMatch(out);
        while (it.hasNext()) {
            const QRegularExpressionMatch match = it.next();

            BrightnessTarget target;
            target.kind = BrightnessTarget::Ddc;
            target.display = match.captured(1).toInt();

            QString vcpOut;
            if (runCommand(QStringLiteral("ddcutil"),
                           {QStringLiteral("--display"), QString::number(target.display),
                            QStringLiteral("getvcp"), QStringLiteral("10"),
                            QStringLiteral("--brief"),
                            QStringLiteral("--maxtries"), QStringLiteral("1,1")},
                           &vcpOut, nullptr)) {
                int current = 0;
                int maximum = 0;
                if (parseVcpBrightness(vcpOut, &current, &maximum)) {
                    target.maxValue = maximum;
                    if (currentPercent && *currentPercent < 0)
                        *currentPercent = qRound(current * 100.0 / maximum);
                }
            }
            targets.append(target);
        }
    }

    return targets;
}

// 按百分比下发到全部目标；任一失败即返回 false 并回填错误
bool applyBrightness(const QList<BrightnessTarget> &targets, int percent, QString *errorOut)
{
    for (const BrightnessTarget &target : targets) {
        QString out;
        QString err;
        bool ok = false;
        if (target.kind == BrightnessTarget::Backlight) {
            // brightnessctl 原生支持百分比
            ok = runCommand(QStringLiteral("brightnessctl"),
                            {QStringLiteral("set"), QStringLiteral("%1%").arg(percent)},
                            &out, &err);
        } else {
            // ddcutil 的 setvcp 收的是绝对原始值，需按上限换算
            const int raw = qRound(percent / 100.0 * target.maxValue);
            ok = runCommand(QStringLiteral("ddcutil"),
                            {QStringLiteral("--display"), QString::number(target.display),
                             QStringLiteral("setvcp"), QStringLiteral("10"), QString::number(raw)},
                            &out, &err);
        }
        if (!ok) {
            if (errorOut)
                *errorOut = (err.isEmpty() ? out : err).trimmed();
            return false;
        }
    }
    return true;
}

// ===== 音频后端（wpctl / WirePlumber）=====
// 控制默认输出（音量 + 静音）与默认输入（麦克风增益 + 静音）。
// 用 @DEFAULT_*@ 别名而非对象 ID：ID 每次重启、每次插拔设备都会变，别名才稳定。
const char *const kWpSink = "@DEFAULT_SINK@";
const char *const kWpSource = "@DEFAULT_SOURCE@";

// 读默认 sink/source 的音量百分比与静音状态；失败返回 false
bool readWpctlVolume(const QString &target, int *percent, bool *muted)
{
    QString out;
    if (!runCommand(QStringLiteral("wpctl"), {QStringLiteral("get-volume"), target}, &out, nullptr))
        return false;

    // 形如 "Volume: 0.80"（静音时追加 " [MUTED]"）
    const QRegularExpression volumeRe(QStringLiteral("Volume:\\s*([0-9]*\\.?[0-9]+)"));
    const QRegularExpressionMatch match = volumeRe.match(out);
    if (!match.hasMatch())
        return false;

    bool ok = false;
    const double factor = match.captured(1).toDouble(&ok);
    if (!ok)
        return false;

    if (percent)
        *percent = qBound(0, qRound(factor * 100.0), 100);
    if (muted)
        *muted = out.contains(QLatin1String("[MUTED]"));
    return true;
}

// 下发音量：界面百分比线性映射到 wpctl 的线性因子（0–100 → 0.00–1.00）
bool setWpctlVolume(const QString &target, int percent, QString *errorOut)
{
    const int clamped = qBound(0, percent, 100);
    QString out;
    QString err;
    if (runCommand(QStringLiteral("wpctl"),
                   {QStringLiteral("set-volume"), target,
                    QString::number(clamped / 100.0, 'f', 2)},
                   &out, &err))
        return true;
    if (errorOut)
        *errorOut = (err.isEmpty() ? out : err).trimmed();
    return false;
}

// 下发静音状态
bool setWpctlMute(const QString &target, bool muted, QString *errorOut)
{
    QString out;
    QString err;
    if (runCommand(QStringLiteral("wpctl"),
                   {QStringLiteral("set-mute"), target,
                    muted ? QStringLiteral("1") : QStringLiteral("0")},
                   &out, &err))
        return true;
    if (errorOut)
        *errorOut = (err.isEmpty() ? out : err).trimmed();
    return false;
}

// 开机套用上次的屏幕亮度；探测不到可调目标、或当前值已一致就跳过
void restoreBrightness()
{
    const QString saved = savedSettingValue(kDisplayBrightnessKey);
    if (saved.isEmpty())
        return;

    bool valid = false;
    const int percent = saved.toInt(&valid);
    if (!valid)
        return;

    int current = -1;
    const QList<BrightnessTarget> targets = detectBrightnessTargets(&current);
    if (targets.isEmpty() || current == percent)
        return;

    applyBrightness(targets, percent, nullptr);
}

// 开机套用上次的音量、麦克风（含静音）。wpctl 依赖 wireplumber，客户端可能比它先
// 起来，故失败时按 500ms 间隔重试若干次；无保存值则什么都不做
void restoreAudioConfig(int attempt = 0)
{
    const QString volume = savedSettingValue(kAudioVolumeKey);
    const QString volumeMuted = savedSettingValue(kAudioVolumeMutedKey);
    const QString mic = savedSettingValue(kAudioMicKey);
    const QString micMuted = savedSettingValue(kAudioMicMutedKey);
    if (volume.isEmpty() && volumeMuted.isEmpty() && mic.isEmpty() && micMuted.isEmpty())
        return;

    bool ok = true;
    auto applyVolume = [&ok](const QString &target, const QString &text) {
        if (text.isEmpty())
            return;
        bool valid = false;
        const int percent = text.toInt(&valid);
        if (valid)
            ok = setWpctlVolume(target, percent, nullptr) && ok;
    };
    auto applyMute = [&ok](const QString &target, const QString &text) {
        if (text.isEmpty())
            return;
        ok = setWpctlMute(target, text == QLatin1String("1"), nullptr) && ok;
    };
    applyVolume(kWpSink, volume);
    applyMute(kWpSink, volumeMuted);
    applyVolume(kWpSource, mic);
    applyMute(kWpSource, micMuted);

    if (!ok && attempt < 10)
        QTimer::singleShot(500, [attempt]() { restoreAudioConfig(attempt + 1); });
}

// ===== 时区 / 时间后端（timedatectl / systemd-timedated）=====
// timedatectl 经 D-Bus 调 systemd-timedated，权限由随包安装的 polkit 规则放行，
// 客户端以普通用户即可改时区 / 时间 / NTP；读取则无需任何权限。
struct TimeInfo
{
    QString timeZone;    // 当前时区，如 Asia/Shanghai
    bool ntp = false;    // NTP 服务是否启用
    bool canNtp = false; // 本机是否有可用的 NTP 服务
};

// 读当前时区/NTP 状态；`timedatectl show` 是稳定的 key=value 输出
bool readTimeInfo(TimeInfo *info)
{
    QString out;
    if (!runCommand(QStringLiteral("timedatectl"), {QStringLiteral("show")}, &out, nullptr))
        return false;

    const QStringList lines = out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        const int eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        const QString key = line.left(eq);
        const QString value = line.mid(eq + 1);
        if (key == QLatin1String("Timezone"))
            info->timeZone = value;
        else if (key == QLatin1String("NTP"))
            info->ntp = (value == QLatin1String("yes"));
        else if (key == QLatin1String("CanNTP"))
            info->canNtp = (value == QLatin1String("yes"));
    }
    return true;
}

// 系统完整时区列表
QStringList listTimeZones()
{
    QString out;
    if (!runCommand(QStringLiteral("timedatectl"), {QStringLiteral("list-timezones")}, &out, nullptr))
        return {};
    return out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

bool setTimeZone(const QString &zone, QString *errorOut)
{
    QString out;
    QString err;
    if (runCommand(QStringLiteral("timedatectl"), {QStringLiteral("set-timezone"), zone}, &out, &err))
        return true;
    if (errorOut)
        *errorOut = (err.isEmpty() ? out : err).trimmed();
    return false;
}

bool setNtpEnabled(bool enabled, QString *errorOut)
{
    QString out;
    QString err;
    if (runCommand(QStringLiteral("timedatectl"),
                   {QStringLiteral("set-ntp"),
                    enabled ? QStringLiteral("true") : QStringLiteral("false")},
                   &out, &err))
        return true;
    if (errorOut)
        *errorOut = (err.isEmpty() ? out : err).trimmed();
    return false;
}

// 手动设置日期时间；需先关闭 NTP，否则 timedatectl 会直接拒绝
bool setDateTime(const QDateTime &dateTime, QString *errorOut)
{
    QString out;
    QString err;
    if (runCommand(QStringLiteral("timedatectl"),
                   {QStringLiteral("set-time"),
                    dateTime.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))},
                   &out, &err))
        return true;
    if (errorOut)
        *errorOut = (err.isEmpty() ? out : err).trimmed();
    return false;
}

// ===== 自定义 NTP 服务器 =====
// timedatectl / polkit 覆盖不到"改服务器地址"，客户端也没有写 /etc 的权限，
// 因此只把期望值写入一个普通用户可写的请求文件，由随包安装的 root systemd
// .path 单元监听其变化，校验后落盘到 timesyncd 的 drop-in 并重启服务。
// 详见 tools/build-deb.sh 中的 vdi-ntp-apply.{path,service} 与 vdi-apply-ntp.sh。
const char *const kNtpRequestPath = "/var/lib/vdi-client/ntp-server";
const char *const kNtpDropInPath = "/etc/systemd/timesyncd.conf.d/vdi.conf";

// 读当前自定义 NTP 服务器；空表示使用系统默认（Debian 的 pool）
QString readNtpServer()
{
    QFile file(QString::fromLatin1(kNtpDropInPath));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};

    const QString content = QString::fromUtf8(file.readAll());
    const QRegularExpression re(QStringLiteral("^\\s*NTP\\s*=\\s*(\\S+)"),
                                QRegularExpression::MultilineOption);
    const QRegularExpressionMatch match = re.match(content);
    return match.hasMatch() ? match.captured(1) : QString();
}

// 只允许主机名 / IPv4 / IPv6 的常用字符，避免把非法内容写进 timesyncd 配置
bool isValidNtpServer(const QString &server)
{
    static const QRegularExpression re(QStringLiteral("^[A-Za-z0-9._:-]+$"));
    return re.match(server).hasMatch();
}

// 写请求文件；root 侧的 .path 单元随后会读取并生效
bool writeNtpServerRequest(const QString &server, QString *errorOut)
{
    QFile file(QString::fromLatin1(kNtpRequestPath));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        if (errorOut)
            *errorOut = file.errorString();
        return false;
    }
    file.write(server.toUtf8());
    file.write("\n");
    file.close();
    return true;
}

// 系统的默认 NTP 服务器：读取主配置里生效的 NTP= / FallbackNTP= 首项，
// 都取不到时回退到 Debian 内置的 pool 名。用于输入框留空时提示实际默认值。
QString systemDefaultNtpServer()
{
    QFile file(QStringLiteral("/etc/systemd/timesyncd.conf"));
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QString content = QString::fromUtf8(file.readAll());
        for (const QString &key : {QStringLiteral("NTP"), QStringLiteral("FallbackNTP")}) {
            const QRegularExpression re(
                QStringLiteral("^\\s*%1\\s*=\\s*(\\S+)").arg(key),
                QRegularExpression::MultilineOption);
            const QRegularExpressionMatch match = re.match(content);
            if (match.hasMatch())
                return match.captured(1);
        }
    }
    return QStringLiteral("0.debian.pool.ntp.org");
}

// 硬件信息：CPU 型号（/proc/cpuinfo 的 model name）
QString readCpuModel()
{
    QFile file(QStringLiteral("/proc/cpuinfo"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    const QRegularExpression re(QStringLiteral("^model name\\s*:\\s*(.+)$"),
                                QRegularExpression::MultilineOption);
    const QRegularExpressionMatch match = re.match(QString::fromUtf8(file.readAll()));
    return match.hasMatch() ? match.captured(1).trimmed() : QString();
}

// 物理内存总量（/proc/meminfo 的 MemTotal，单位 kB）
quint64 readTotalMemoryBytes()
{
    QFile file(QStringLiteral("/proc/meminfo"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return 0;
    const QRegularExpression re(QStringLiteral("^MemTotal:\\s*(\\d+) kB"),
                                QRegularExpression::MultilineOption);
    const QRegularExpressionMatch match = re.match(QString::fromUtf8(file.readAll()));
    if (!match.hasMatch())
        return 0;
    return match.captured(1).toULongLong() * 1024ULL;
}

// 内存类型（DDR3/DDR4/LPDDR4 等）：由随包的 root 单元开机执行 dmidecode 采集后
// 写入该文件，供客户端显示。x86 才有 SMBIOS，取不到时返回空字符串。
QString readMemoryType()
{
    QFile file(QStringLiteral("/var/lib/vdi-client/memory-type"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    return QString::fromUtf8(file.readAll()).trimmed();
}

// 字节数转可读字符串（按 1024 进制，自动选择 GiB / MiB）
QString formatBytes(quint64 bytes)
{
    if (bytes == 0)
        return QString();
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    if (bytes >= quint64(kGiB))
        return QStringLiteral("%1 GiB").arg(bytes / kGiB, 0, 'f', 1);
    return QStringLiteral("%1 MiB").arg(bytes / (1024.0 * 1024.0), 0, 'f', 0);
}

// 由 lsblk 的 TRAN 与 /sys 推断存储总线类型，映射成用户可读的标签。
// TRAN 是总线而非外形规格，NVMe 统一显示为 M.2（实际也可能是 U.2/PCIe 插卡）。
QString storageBusLabel(const QString &deviceName, const QString &transport)
{
    if (transport == QLatin1String("nvme"))
        return QStringLiteral("M.2");
    if (transport == QLatin1String("usb"))
        return QStringLiteral("USB");
    if (transport == QLatin1String("sata") || transport == QLatin1String("ata"))
        return QStringLiteral("SATA");
    if (transport == QLatin1String("sas"))
        return QStringLiteral("SAS");
    if (transport == QLatin1String("ufs"))
        return QStringLiteral("UFS");
    if (transport == QLatin1String("mmc")) {
        // mmcblk 既可能是 eMMC 也可能是 SD 卡，用 device/type 区分
        QFile typeFile(QStringLiteral("/sys/block/%1/device/type").arg(deviceName));
        if (typeFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
            const QString type = QString::fromUtf8(typeFile.readAll()).trimmed();
            if (type == QLatin1String("MMC"))
                return QStringLiteral("eMMC");
            if (type == QLatin1String("SD"))
                return QStringLiteral("SD");
        }
        return QStringLiteral("eMMC/SD");
    }
    return transport;
}

struct StorageDiskInfo {
    quint64 bytes = 0;
    QString bus;
};

// 系统盘（根分区所在物理盘）的信息：整盘容量 + 总线类型。
// 由 lsblk 的 JSON 输出定位根分区，再取其父物理盘；
// 定位不到（如 LVM/加密、或根直接位于整盘）时返回空结构，由调用方回退。
StorageDiskInfo readSystemDiskInfo()
{
    StorageDiskInfo info;
    QString out;
    if (!runCommand(QStringLiteral("lsblk"),
                    {QStringLiteral("-b"), QStringLiteral("-J"), QStringLiteral("-o"),
                     QStringLiteral("NAME,SIZE,TYPE,PKNAME,TRAN,MOUNTPOINTS")},
                    &out, nullptr))
        return info;

    const QJsonObject root = QJsonDocument::fromJson(out.toUtf8()).object();

    // lsblk 把分区挂在父盘的 children 下，这里迭代拍平成一张扁平表
    QList<QJsonObject> devices;
    QList<QJsonArray> pending{root.value(QStringLiteral("blockdevices")).toArray()};
    while (!pending.isEmpty()) {
        const QJsonArray array = pending.takeLast();
        for (const QJsonValue &value : array) {
            const QJsonObject device = value.toObject();
            devices.append(device);
            const QJsonArray children = device.value(QStringLiteral("children")).toArray();
            if (!children.isEmpty())
                pending.append(children);
        }
    }

    for (const QJsonObject &device : devices) {
        bool holdsRoot = false;
        for (const QJsonValue &mountPoint : device.value(QStringLiteral("mountpoints")).toArray()) {
            if (mountPoint.isString() && mountPoint.toString() == QLatin1String("/")) {
                holdsRoot = true;
                break;
            }
        }
        if (!holdsRoot)
            continue;

        // 根直接位于整盘（无父盘）时就是它自己
        if (device.value(QStringLiteral("type")).toString() == QLatin1String("disk")) {
            info.bytes = quint64(device.value(QStringLiteral("size")).toInteger());
            info.bus = storageBusLabel(device.value(QStringLiteral("name")).toString(),
                                       device.value(QStringLiteral("tran")).toString());
            return info;
        }

        const QString parent = device.value(QStringLiteral("pkname")).toString();
        for (const QJsonObject &candidate : devices) {
            if (candidate.value(QStringLiteral("name")).toString() == parent
                && candidate.value(QStringLiteral("type")).toString() == QLatin1String("disk")) {
                info.bytes = quint64(candidate.value(QStringLiteral("size")).toInteger());
                info.bus = storageBusLabel(parent,
                                           candidate.value(QStringLiteral("tran")).toString());
                return info;
            }
        }
    }
    return info;
}

// ===== 设置页探测快照 =====
// 设置弹窗打开时要读取的系统状态（NM 配置 / sshd / 输出与亮度 / 音量 / 时区 /
// NTP / 硬件）。这些读取都要起子进程（nmcli、timedatectl、ddcutil、wpctl、lsblk…），
// 在 UI 线程同步执行会让弹窗延迟数秒才显示。这里把全部读取集中成一个纯数据快照，
// 交给后台线程执行，结果回到 UI 线程后再回填控件。
struct SettingsProbe
{
    // 网络
    QStringList wiredDevices;
    QString selectedDevice;
    QString targetConnection;
    bool dhcp = true;
    Ipv4Config savedConfig; // 连接配置里保存的静态值
    Ipv4Config liveConfig;  // 设备当前实际生效的地址（DHCP 展示用）
    // SSH
    bool sshEnabled = false;
    // 显示
    OutputInfo displayOutput;
    // 亮度
    QList<BrightnessTarget> brightnessTargets;
    int brightnessPercent = -1;
    // 声音
    int sinkPercent = -1;
    bool sinkMuted = false;
    bool sinkAvailable = false;
    int sourcePercent = -1;
    bool sourceMuted = false;
    bool sourceAvailable = false;
    // 时间
    TimeInfo timeInfo;
    bool timeReadable = false;
    QStringList timeZones;
    // NTP
    QString ntpServer;
    QString defaultNtpServer;
    // 硬件
    QString cpuModel;
    quint64 memBytes = 0;
    QString memType;
    StorageDiskInfo disk;
};

// 采集某张网卡的 NetworkManager 配置（单网卡允许回退到通配连接）
void gatherNetworkProbe(const QString &device, int deviceCount, SettingsProbe *probe)
{
    if (device.isEmpty())
        return;

    // 一次 device show 同时拿到激活连接名与生效地址
    const DeviceLiveState live = readDeviceLiveState(device);
    probe->liveConfig = live.liveIpv4;

    QString connection = live.activeConnection;
    QMap<QString, QString> fields;
    if (connection.isEmpty()) {
        // 未激活：回退找专属/通配连接，这份属性同时用于静态 IPv4 回显
        const EthernetConnection match = resolveEthernetConnection(device, deviceCount);
        connection = match.name;
        fields = match.fields;
    } else {
        fields = readConnectionFields(connection);
    }

    probe->targetConnection = connection;
    probe->savedConfig = ipv4ConfigFromFields(fields);
    probe->dhcp = probe->savedConfig.dhcp;
}

// 全量采集（设置页打开时在后台线程调用）。各组之间互不依赖，按组并行执行，
// 整体耗时约等于最慢的一组（网络 nmcli 链 / 亮度 DDC 探测）而非各项之和。
SettingsProbe collectSettingsProbe()
{
    SettingsProbe probe;

    // 网络：设备列表 + 当前连接配置（内部多次 nmcli，组内保持串行）
    std::thread networkThread([&probe]() {
        probe.wiredDevices = listWiredDevices();
        const QString routeIface = defaultRouteIface();
        if (probe.wiredDevices.contains(routeIface))
            probe.selectedDevice = routeIface;
        else if (!probe.wiredDevices.isEmpty())
            probe.selectedDevice = probe.wiredDevices.first();
        gatherNetworkProbe(probe.selectedDevice, probe.wiredDevices.size(), &probe);
    });
    std::thread sshThread([&probe]() { probe.sshEnabled = isSshServiceEnabled(); });
    std::thread displayThread([&probe]() { probe.displayOutput = currentOutput(readOutputs()); });
    std::thread brightnessThread([&probe]() {
        probe.brightnessTargets = detectBrightnessTargets(&probe.brightnessPercent);
    });
    std::thread audioThread([&probe]() {
        probe.sinkAvailable =
            readWpctlVolume(QLatin1String(kWpSink), &probe.sinkPercent, &probe.sinkMuted);
        probe.sourceAvailable =
            readWpctlVolume(QLatin1String(kWpSource), &probe.sourcePercent, &probe.sourceMuted);
    });
    std::thread timeThread([&probe]() {
        probe.timeReadable = readTimeInfo(&probe.timeInfo);
        probe.timeZones = listTimeZones();
        probe.ntpServer = readNtpServer();
        probe.defaultNtpServer = systemDefaultNtpServer();
    });
    std::thread hardwareThread([&probe]() {
        probe.cpuModel = readCpuModel();
        probe.memBytes = readTotalMemoryBytes();
        probe.memType = readMemoryType();
        probe.disk = readSystemDiskInfo();
    });

    networkThread.join();
    sshThread.join();
    displayThread.join();
    brightnessThread.join();
    audioThread.join();
    timeThread.join();
    hardwareThread.join();

    return probe;
}
} // namespace

// 构造函数：初始化登录窗口
LoginWindow::LoginWindow(QWidget *parent)
    : QMainWindow(parent)
    , m_serverEdit(nullptr)
    , m_usernameEdit(nullptr)
    , m_passwordEdit(nullptr)
    , m_rememberPasswordCheckBox(nullptr)
    , m_autoLoginCheckBox(nullptr)
    , m_powerButton(nullptr)
    , m_powerMenu(nullptr)
    , m_powerShutdownAction(nullptr)
    , m_powerRestartAction(nullptr)
    , m_settingsButton(nullptr)
    , m_loginButton(nullptr)
    , m_statusLabel(nullptr)
    , m_networkManager(nullptr)
    , m_titleLabel(nullptr)
    , m_vmListWidget(nullptr)
    , m_vmListContainer(nullptr)
    , m_backButton(nullptr)
    , m_refreshButton(nullptr)
    , m_vmTitleLabel(nullptr)
    , m_vmStatusLabel(nullptr)
    , m_stackedWidget(nullptr)
    , m_currentLanguage("en_US")
    , m_rdpProcess(nullptr)
    , m_heartbeatTimer(nullptr)
    , m_powerActionBusy(false)
{
    qInfo() << "LoginWindow constructor called";

    // 套用上次选择的分辨率与旋转（cage 不保存输出配置，只能由客户端在启动时重放）
    restoreDisplayConfig();

    // 套用上次的屏幕亮度、音量与麦克风（设备层不保证一定记住，统一由客户端重放）
    restoreBrightness();
    restoreAudioConfig();

    // 初始化多语言翻译字典
    initTranslations();

    // 配置SSL，禁用证书验证（用于开发环境）
    QSslConfiguration sslConfig = QSslConfiguration::defaultConfiguration();
    sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
    QSslConfiguration::setDefaultConfiguration(sslConfig);

    // 创建网络访问管理器，用于处理HTTP请求
    m_networkManager = new QNetworkAccessManager(this);

    // 设置用户界面
    setupUi();

    // 加载保存的设置
    loadSettings();

    // 检查是否需要自动登录
    if (m_autoLoginCheckBox->isChecked() &&
        !m_serverEdit->text().trimmed().isEmpty() &&
        !m_usernameEdit->text().trimmed().isEmpty() &&
        !m_passwordEdit->text().isEmpty()) {
        // 延迟一下再自动登录，确保UI完全加载
        QTimer::singleShot(500, this, [this]() {
            onLoginClicked();
        });
    }
}

// 析构函数：清理资源
LoginWindow::~LoginWindow()
{
    if (m_rdpProcess) {
        if (m_rdpProcess->state() == QProcess::Running) {
            m_rdpProcess->terminate();
            if (!m_rdpProcess->waitForFinished(3000)) {
                m_rdpProcess->kill();
            }
        }
        delete m_rdpProcess;
        m_rdpProcess = nullptr;
    }
}

// 设置主窗口用户界面
// 使用QStackedWidget实现登录页面和虚拟机列表页面的切换
void LoginWindow::setupUi()
{
    QWidget *centralWidget = new QWidget(this);
    setCentralWidget(centralWidget);

    centralWidget->setStyleSheet(
        "QWidget { background-color: qlineargradient(x1:0, y1:0, x2:0, y2:1, stop:0 #dbeafe, stop:1 #93c5fd); }"
    );

    QVBoxLayout *mainLayout = new QVBoxLayout(centralWidget);
    mainLayout->setSpacing(0);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    m_stackedWidget = new QStackedWidget(this);
    mainLayout->addWidget(m_stackedWidget);

    QWidget *loginWidget = new QWidget();
    setupLoginUi(loginWidget);
    m_stackedWidget->addWidget(loginWidget);

    QWidget *vmListWidget = new QWidget();
    setupVmListUi(vmListWidget);
    m_stackedWidget->addWidget(vmListWidget);

    m_stackedWidget->setCurrentIndex(0);

    setWindowTitle("VDI Client");
    setWindowIcon(QIcon(":/logo.png"));
    resize(600, 650);
    setMinimumSize(480, 560);
}

// 设置登录页面用户界面
void LoginWindow::setupLoginUi(QWidget *widget)
{
    QVBoxLayout *mainLayout = new QVBoxLayout(widget);
    mainLayout->setSpacing(0);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    QWidget *containerWidget = new QWidget();
    containerWidget->setStyleSheet(
        "QWidget {"
        "   background-color: #f5f7fa;"
        "   border-radius: 12px;"
        "}"
    );
    containerWidget->setMaximumWidth(420);

    QVBoxLayout *containerLayout = new QVBoxLayout(containerWidget);
    containerLayout->setSpacing(25);
    containerLayout->setContentsMargins(40, 40, 40, 40);

    m_titleLabel = new QLabel(translate("title"));
    m_titleLabel->setAlignment(Qt::AlignCenter);
    m_titleLabel->setStyleSheet(
        "font-size: 24px;"
        "font-weight: bold;"
        "color: #2c3e50;"
        "padding: 10px 0;"
    );
    containerLayout->addWidget(m_titleLabel);

    QString inputStyle = (
        "QLineEdit {"
        "   background-color: white;"
        "   border: 2px solid #e1e8ed;"
        "   border-radius: 8px;"
        "   padding: 12px 15px;"
        "   font-size: 14px;"
        "   color: #4a5568;"
        "}"
        "QLineEdit:focus {"
        "   border: 2px solid #3b82f6;"
        "   background-color: white;"
        "}"
    );

    m_serverEdit = new QLineEdit();
    m_serverEdit->setPlaceholderText(translate("server"));
    m_serverEdit->setMinimumHeight(45);
    m_serverEdit->setStyleSheet(inputStyle);
    containerLayout->addWidget(m_serverEdit);

    m_usernameEdit = new QLineEdit();
    m_usernameEdit->setPlaceholderText(translate("username"));
    m_usernameEdit->setMinimumHeight(45);
    m_usernameEdit->setStyleSheet(inputStyle);
    containerLayout->addWidget(m_usernameEdit);

    m_passwordEdit = new QLineEdit();
    m_passwordEdit->setPlaceholderText(translate("password"));
    m_passwordEdit->setEchoMode(QLineEdit::Password);
    m_passwordEdit->setMinimumHeight(45);
    m_passwordEdit->setStyleSheet(inputStyle);
    containerLayout->addWidget(m_passwordEdit);

    QHBoxLayout *optionsLayout = new QHBoxLayout();
    optionsLayout->setSpacing(15);

    QString checkboxStyle = (
        "QCheckBox {"
        "   font-size: 13px;"
        "   color: #64748b;"
        "   spacing: 5px;"
        "}"
        "QCheckBox::indicator {"
        "   width: 18px;"
        "   height: 18px;"
        "   border: 2px solid #cbd5e1;"
        "   border-radius: 4px;"
        "   background-color: white;"
        "}"
        "QCheckBox::indicator:checked {"
        "   background-color: #3b82f6;"
        "   border-color: #3b82f6;"
        "}"
        "QCheckBox::indicator:checked:hover {"
        "   background-color: #2563eb;"
        "}"
    );

    m_rememberPasswordCheckBox = new QCheckBox(translate("remember_password"));
    m_rememberPasswordCheckBox->setStyleSheet(checkboxStyle);
    optionsLayout->addWidget(m_rememberPasswordCheckBox);

    m_autoLoginCheckBox = new QCheckBox(translate("auto_login"));
    m_autoLoginCheckBox->setStyleSheet(checkboxStyle);
    connect(m_autoLoginCheckBox, &QCheckBox::checkStateChanged, this, &LoginWindow::onAutoLoginChanged);
    optionsLayout->addWidget(m_autoLoginCheckBox);

    optionsLayout->addStretch();

    // 图标按钮组：电源 + 设置，紧凑排列（统一标准按钮外观，保证几何一致、水平对齐）
    QHBoxLayout *iconButtonLayout = new QHBoxLayout();
    iconButtonLayout->setSpacing(8);

    QString iconButtonStyle = (
        "QPushButton {"
        "   background-color: #f1f5f9;"
        "   border: none;"
        "   border-radius: 6px;"
        "}"
        "QPushButton:hover {"
        "   background-color: #e2e8f0;"
        "}"
        "QPushButton:pressed {"
        "   background-color: #cbd5e1;"
        "}"
    );

    // 电源按钮（关机 / 重启，点击弹出操作菜单）
    m_powerButton = new QPushButton();
    m_powerButton->setIcon(emojiIcon("\xE2\x8F\xBB\xEF\xB8\x8F", 24, 2.5));
    m_powerButton->setIconSize(QSize(24, 24));
    m_powerButton->setFixedSize(45, 38);
    m_powerButton->setToolTip(translate("system_operations"));
    m_powerButton->setStyleSheet(iconButtonStyle);

    m_powerMenu = new QMenu(this);
    m_powerMenu->setStyleSheet(
        "QMenu {"
        "   background-color: white;"
        "   border: 1px solid #e1e8ed;"
        "   border-radius: 8px;"
        "   padding: 5px;"
        "}"
        "QMenu::item {"
        "   padding: 8px 20px;"
        "   border-radius: 4px;"
        "}"
        "QMenu::item:selected {"
        "   background-color: #3b82f6;"
        "   color: white;"
        "}"
    );
    m_powerShutdownAction = m_powerMenu->addAction(translate("shutdown"));
    m_powerRestartAction = m_powerMenu->addAction(translate("restart_system"));
    connect(m_powerButton, &QPushButton::clicked, this, [this]() {
        m_powerMenu->popup(m_powerButton->mapToGlobal(
            QPoint(0, m_powerButton->height() + 6)));
    });
    connect(m_powerShutdownAction, &QAction::triggered, this, [this]() {
        doSystemPower(false);
    });
    connect(m_powerRestartAction, &QAction::triggered, this, [this]() {
        doSystemPower(true);
    });

    // 设置按钮
    m_settingsButton = new QPushButton();
    m_settingsButton->setIcon(emojiIcon("\xE2\x9A\x99\xEF\xB8\x8F"));
    m_settingsButton->setIconSize(QSize(24, 24));
    m_settingsButton->setFixedSize(45, 38);
    m_settingsButton->setToolTip(translate("settings"));
    m_settingsButton->setStyleSheet(iconButtonStyle);
    connect(m_settingsButton, &QPushButton::clicked, this, &LoginWindow::onSettingsButtonClicked);
    iconButtonLayout->addWidget(m_settingsButton);
    iconButtonLayout->addWidget(m_powerButton);

    optionsLayout->addLayout(iconButtonLayout);

    containerLayout->addLayout(optionsLayout);

    m_loginButton = new QPushButton(translate("login"));
    m_loginButton->setMinimumHeight(50);
    m_loginButton->setStyleSheet(
        "QPushButton {"
        "   background-color: qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #3b82f6, stop:1 #2563eb);"
        "   color: white;"
        "   border: none;"
        "   border-radius: 8px;"
        "   font-size: 16px;"
        "   font-weight: bold;"
        "   padding: 12px;"
        "}"
        "QPushButton:hover {"
        "   background-color: qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #2563eb, stop:1 #1d4ed8);"
        "}"
        "QPushButton:pressed {"
        "   background-color: #1e40af;"
        "}"
        "QPushButton:disabled {"
        "   background-color: #cbd5e1;"
        "   color: #94a3b8;"
        "}"
    );
    connect(m_loginButton, &QPushButton::clicked, this, &LoginWindow::onLoginClicked);
    containerLayout->addWidget(m_loginButton);

    m_statusLabel = new QLabel();
    m_statusLabel->setAlignment(Qt::AlignCenter);
    m_statusLabel->setStyleSheet(
        "font-size: 13px;"
        "color: #dc3545;"
        "padding: 5px;"
    );
    m_statusLabel->hide();
    containerLayout->addWidget(m_statusLabel);

    containerLayout->addStretch();

    mainLayout->addStretch();
    mainLayout->addWidget(containerWidget, 0, Qt::AlignCenter);
    mainLayout->addStretch();
}

// 设置虚拟机列表页面用户界面
void LoginWindow::setupVmListUi(QWidget *widget)
{
    QVBoxLayout *mainLayout = new QVBoxLayout(widget);
    mainLayout->setSpacing(0);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    widget->setStyleSheet(
        "QWidget { background-color: qlineargradient(x1:0, y1:0, x2:0, y2:1, stop:0 #dbeafe, stop:1 #93c5fd); }"
    );

    QWidget *containerWidget = new QWidget();
    containerWidget->setStyleSheet(
        "QWidget {"
        "   background-color: #f5f7fa;"
        "   border-radius: 12px;"
        "}"
    );
    containerWidget->setMaximumWidth(800);

    QVBoxLayout *containerLayout = new QVBoxLayout(containerWidget);
    containerLayout->setSpacing(25);
    containerLayout->setContentsMargins(40, 40, 40, 40);

    m_vmTitleLabel = new QLabel(translate("vm_list_title"));
    m_vmTitleLabel->setAlignment(Qt::AlignCenter);
    m_vmTitleLabel->setStyleSheet(
        "font-size: 24px;"
        "font-weight: bold;"
        "color: #2c3e50;"
        "padding: 10px 0;"
    );
    containerLayout->addWidget(m_vmTitleLabel);

    m_vmListWidget = new QWidget();
    m_vmListWidget->setStyleSheet(
        "QWidget {"
        "   background-color: #f5f7fa;"
        "   border-radius: 8px;"
        "}"
    );

    QVBoxLayout *vmListLayout = new QVBoxLayout(m_vmListWidget);
    vmListLayout->setSpacing(15);
    vmListLayout->setContentsMargins(20, 20, 20, 20);

    containerLayout->addWidget(m_vmListWidget);

    // 创建按钮容器，与虚拟机列表项保持相同的边距
    QWidget *buttonContainerWidget = new QWidget();
    buttonContainerWidget->setStyleSheet(
        "QWidget {"
        "   background-color: #f5f7fa;"
        "   border-radius: 8px;"
        "}"
    );

    QVBoxLayout *buttonContainerLayout = new QVBoxLayout(buttonContainerWidget);
    buttonContainerLayout->setSpacing(15);
    buttonContainerLayout->setContentsMargins(20, 20, 20, 20);

    QHBoxLayout *buttonLayout = new QHBoxLayout();
    buttonLayout->setSpacing(15);

    QString buttonStyle = (
        "QPushButton {"
        "   background-color: white;"
        "   border: 2px solid #e1e8ed;"
        "   border-radius: 8px;"
        "   font-size: 14px;"
        "   padding: 10px 20px;"
        "   color: #4400ff;"
        "}"
        "QPushButton:hover {"
        "   border-color: #3b82f6;"
        "   background-color: #f0f9ff;"
        "}"
        "QPushButton:pressed {"
        "   background-color: #e1e8ed;"
        "}"
        "QPushButton:disabled {"
        "   background-color: #cbd5e1;"
        "   color: #94a3b8;"
        "}"
    );

    m_backButton = new QPushButton(translate("back"));
    m_backButton->setStyleSheet(buttonStyle);
    connect(m_backButton, &QPushButton::clicked, this, &LoginWindow::onBackClicked);
    buttonLayout->addWidget(m_backButton);

    m_changePasswordButton = new QPushButton(translate("change_password"));
    m_changePasswordButton->setStyleSheet(buttonStyle);
    connect(m_changePasswordButton, &QPushButton::clicked, this, &LoginWindow::onChangePasswordClicked);
    buttonLayout->addWidget(m_changePasswordButton);

    buttonLayout->addStretch();

    m_refreshButton = new QPushButton(translate("refresh"));
    m_refreshButton->setStyleSheet(buttonStyle);
    connect(m_refreshButton, &QPushButton::clicked, this, &LoginWindow::onRefreshClicked);
    buttonLayout->addWidget(m_refreshButton);

    buttonContainerLayout->addLayout(buttonLayout);
    containerLayout->addWidget(buttonContainerWidget);

    m_vmStatusLabel = new QLabel();
    m_vmStatusLabel->setAlignment(Qt::AlignCenter);
    m_vmStatusLabel->setStyleSheet(
        "font-size: 13px;"
        "color: #64748b;"
        "padding: 5px;"
    );
    m_vmStatusLabel->hide();
    containerLayout->addWidget(m_vmStatusLabel);

    mainLayout->addStretch();
    mainLayout->addWidget(containerWidget, 0, Qt::AlignCenter);
    mainLayout->addStretch();
}

// 创建虚拟机列表项控件
QFrame* LoginWindow::createVmItemWidget(const QString &vmName, const QString &vmId, const QString &status)
{
    QFrame *frame = new QFrame();
    frame->setStyleSheet(
        "QFrame {"
        "   background-color: #f5f7fa;"
        "   border: 2px solid #e1e8ed;"
        "   border-radius: 8px;"
        "   padding: 20px;"
        "}"
    );

    QVBoxLayout *frameLayout = new QVBoxLayout(frame);
    frameLayout->setSpacing(15);
    frameLayout->setContentsMargins(0, 0, 0, 0);

    QHBoxLayout *headerLayout = new QHBoxLayout();
    headerLayout->setSpacing(15);

    QLabel *nameLabel = new QLabel(vmName);
    nameLabel->setStyleSheet(
        "font-size: 20px;"
        "font-weight: bold;"
        "color: #1e40af;"
        "background-color: #dbeafe;"
        "padding: 8px 12px;"
        "border-radius: 6px;"
    );
    headerLayout->addWidget(nameLabel);

    headerLayout->addStretch();

    QString statusText = status.isEmpty() ? translate("status_unknown") : status;
    QString statusColor = "#64748b";
    if (status == "running") {
        statusText = translate("status_running");
        statusColor = "#10b981";
    } else if (status == "stopped") {
        statusText = translate("status_stopped");
        statusColor = "#ef4444";
    } else if (status == "paused") {
        statusText = translate("status_paused");
        statusColor = "#f59e0b";
    }

    QLabel *statusLabel = new QLabel(statusText);
    statusLabel->setStyleSheet(
        "font-size: 14px;"
        "font-weight: bold;"
        "color: " + statusColor + ";"
        "padding: 8px 15px;"
        "background-color: white;"
        "border-radius: 6px;"
        "border: 2px solid " + statusColor + ";"
    );
    headerLayout->addWidget(statusLabel);

    m_vmStatusLabels[vmId] = statusLabel;

    frameLayout->addLayout(headerLayout);

    QHBoxLayout *buttonLayout = new QHBoxLayout();
    buttonLayout->setSpacing(15);

    QString actionButtonStyle = (
        "QPushButton {"
        "   background-color: #93c5fd;"
        "   border: none;"
        "   border-radius: 6px;"
        "   font-size: 15px;"
        "   padding: 12px 24px;"
        "   color: white;"
        "}"
        "QPushButton:hover {"
        "   background-color: #60a5fa;"
        "}"
        "QPushButton:pressed {"
        "   background-color: #1e40af;"
        "}"
        "QPushButton:disabled {"
        "   background-color: #cbd5e1;"
        "   color: #94a3b8;"
        "}"
    );

    QPushButton *startButton = new QPushButton(translate("start"));
    startButton->setStyleSheet(actionButtonStyle);
    connect(startButton, &QPushButton::clicked, this, [this, vmId]() {
        onVmStartClicked(vmId);
    });
    buttonLayout->addWidget(startButton);

    m_vmStartButtons[vmId] = startButton;

    QPushButton *stopButton = new QPushButton(translate("stop"));
    stopButton->setStyleSheet(actionButtonStyle);
    connect(stopButton, &QPushButton::clicked, this, [this, vmId]() {
        onVmStopClicked(vmId);
    });
    buttonLayout->addWidget(stopButton);

    QPushButton *restartButton = new QPushButton(translate("restart"));
    restartButton->setStyleSheet(actionButtonStyle);
    connect(restartButton, &QPushButton::clicked, this, [this, vmId]() {
        onVmRestartClicked(vmId);
    });
    buttonLayout->addWidget(restartButton);

    QPushButton *restoreButton = new QPushButton(translate("restore"));
    restoreButton->setStyleSheet(actionButtonStyle);
    restoreButton->setVisible(false);
    m_vmRestoreButtons[vmId] = restoreButton;
    connect(restoreButton, &QPushButton::clicked, this, [this, vmId]() {
        onVmRestoreClicked(vmId);
    });
    buttonLayout->addWidget(restoreButton);

    QPushButton *connectButton = new QPushButton(translate("connect_vm"));
    connectButton->setStyleSheet(actionButtonStyle);
    connect(connectButton, &QPushButton::clicked, this, [this, vmId]() {
        onVmConnectClicked(vmId);
    });
    buttonLayout->addWidget(connectButton);

    m_vmConnectButtons[vmId] = connectButton;

    frameLayout->addLayout(buttonLayout);

    return frame;
}

// 清空虚拟机列表控件中的所有子项
void LoginWindow::updateVmListWidget()
{
    QVBoxLayout *vmListLayout = qobject_cast<QVBoxLayout*>(m_vmListWidget->layout());
    if (vmListLayout) {
        while (vmListLayout->count()) {
            QLayoutItem *item = vmListLayout->takeAt(0);
            if (item->widget()) {
                item->widget()->deleteLater();
            }
            delete item;
        }
    }
}

// 处理登录按钮点击事件
void LoginWindow::onLoginClicked()
{
    QString server = m_serverEdit->text().trimmed();
    QString username = m_usernameEdit->text().trimmed();
    QString password = m_passwordEdit->text().trimmed();

    if (server.isEmpty()) {
        QMessageBox::warning(this, translate("alert_title"), translate("enter_server_address"));
        m_serverEdit->setFocus();
        return;
    }

    if (username.isEmpty()) {
        QMessageBox::warning(this, translate("alert_title"), translate("enter_username"));
        m_usernameEdit->setFocus();
        return;
    }

    if (password.isEmpty()) {
        QMessageBox::warning(this, translate("alert_title"), translate("enter_password"));
        m_passwordEdit->setFocus();
        return;
    }

    m_loginButton->setEnabled(false);
    m_loginButton->setText(translate("logging_in"));
    m_statusLabel->clear();
    m_statusLabel->show();
    checkServerHealth(server, username, password);
}

// 检查服务器健康状态
void LoginWindow::checkServerHealth(const QString &server, const QString &username, const QString &password)
{
    m_server = server;

    QString urlStr = buildApiUrl("api/v1/auth/health");

    QUrl url(urlStr);
    QNetworkRequest request(url);
    request.setTransferTimeout(5000);

    QSslConfiguration sslConfig = request.sslConfiguration();
    sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
    request.setSslConfiguration(sslConfig);

    m_healthCheckData.clear();

    QNetworkReply *reply = m_networkManager->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, server, username, password]() {
        onHealthCheckReply(reply, server, username, password);
    });
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        QByteArray data = reply->readAll();
        m_healthCheckData.append(data);
    });
}

// 处理服务器健康检查响应
void LoginWindow::onHealthCheckReply(QNetworkReply *reply, const QString &server, const QString &username, const QString &password)
{
    if (reply->error() != QNetworkReply::NoError) {
        reply->deleteLater();
        m_loginButton->setEnabled(true);
        m_loginButton->setText(translate("login"));
        m_statusLabel->setText(translate("network_error"));
        return;
    }

    QByteArray responseData = m_healthCheckData;
    reply->deleteLater();

    QString response = QString::fromUtf8(responseData).trimmed();

    if (response == "ok") {
        sendLoginRequest(server, username, password);
    } else {
        m_loginButton->setEnabled(true);
        m_loginButton->setText(translate("login"));
        m_statusLabel->setText(translate("login_failed"));
        QMessageBox::warning(this, translate("login_failed"), translate("server_unreachable"));
    }
}

bool LoginWindow::validateAndNormalizeServer(QString &server)
{
    QString input = server.trimmed();

    if (input.contains("://") || input.startsWith("http://") || input.startsWith("https://")) {
        return false;
    }

    if (input.endsWith("/")) {
        return false;
    }

    QRegularExpression ipWithPortRegex(R"(^((25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)\.){3}(25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?):([0-9]{1,5})$)");
    QRegularExpression ipOnlyRegex(R"(^((25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)\.){3}(25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)$)");
    QRegularExpression domainWithPortRegex(R"(^([a-zA-Z0-9]([a-zA-Z0-9\-]{0,61}[a-zA-Z0-9])?\.)+[a-zA-Z]{2,}:([0-9]{1,5})$)");
    QRegularExpression domainOnlyRegex(R"(^([a-zA-Z0-9]([a-zA-Z0-9\-]{0,61}[a-zA-Z0-9])?\.)+[a-zA-Z]{2,}$)");

    if (ipWithPortRegex.match(input).hasMatch()) {
        server = input;
        return true;
    }

    if (ipOnlyRegex.match(input).hasMatch()) {
        server = input + ":443";
        return true;
    }

    if (domainWithPortRegex.match(input).hasMatch()) {
        server = input;
        return true;
    }

    if (domainOnlyRegex.match(input).hasMatch()) {
        server = input + ":443";
        return true;
    }

    return false;
}

void LoginWindow::sendLoginRequest(const QString &server, const QString &username, const QString &password)
{
    QString normalizedServer = server;
    if (!validateAndNormalizeServer(normalizedServer)) {
        m_loginButton->setEnabled(true);
        m_loginButton->setText(translate("login"));
        m_statusLabel->setText(translate("invalid_server_format"));
        m_statusLabel->show();
        QMessageBox::warning(this, translate("login_failed"), translate("invalid_server_format"));
        return;
    }

    QString urlStr = buildApiUrl("api/v1/auth/login");

    QUrl url(urlStr);
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setTransferTimeout(5000);

    QSslConfiguration sslConfig = request.sslConfiguration();
    sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
    request.setSslConfiguration(sslConfig);

    QJsonObject json;
    json["username"] = username;
    json["password"] = password;
    json["client_type"] = "thinos_client";
    json["login_server"] = normalizedServer;

    QJsonDocument doc(json);
    QByteArray data = doc.toJson();

    QNetworkReply *reply = m_networkManager->post(request, data);
    connect(reply, &QNetworkReply::errorOccurred, this, &LoginWindow::onLoginError);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onLoginReply(reply);
    });
}

// 处理登录响应
void LoginWindow::onLoginReply(QNetworkReply *reply)
{
    reply->deleteLater();

    QByteArray responseData = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (!doc.isNull() && doc.isObject()) {
        QJsonObject json = doc.object();

        if (json.contains("code")) {
            if (json["code"].toInt() == 0) {
                m_statusLabel->clear();
                m_statusLabel->hide();

                QJsonObject data = json["data"].toObject();
                m_token = data.value("token").toString();
                m_username = data.value("username").toString();
                m_server = m_serverEdit->text().trimmed();

                // 保存登录信息
                saveSettings();

                m_stackedWidget->setCurrentIndex(1);
                startHeartbeat();
                fetchVmList();
                return;
            } else if (json["code"].toInt() == 423) {
                m_loginButton->setEnabled(true);
                m_loginButton->setText(translate("login"));
                m_statusLabel->setText(translate("account_locked"));
                m_statusLabel->show();
                return;
            }
        }
    }

    // 处理其他错误情况
    m_loginButton->setEnabled(true);
    m_loginButton->setText(translate("login"));
    m_statusLabel->setText(translate("invalid_username_password"));
    m_statusLabel->show();
    QMessageBox::warning(this, translate("login_failed"), translate("invalid_username_password"));
}

// 处理登录错误
void LoginWindow::onLoginError(QNetworkReply::NetworkError error)
{
    Q_UNUSED(error);
}

// 处理自动登录复选框状态改变事件
void LoginWindow::onAutoLoginChanged(Qt::CheckState state)
{
    Q_UNUSED(state);
    // 立即保存设置，确保取消自动登录后不会在下次启动时自动登录
    saveSettings();
}

// 处理设置按钮点击事件
void LoginWindow::onSettingsButtonClicked()
{
    showSettingsDialog();
}

// 显示系统设置弹窗（瘦客户机：IP模式 / 分辨率 / 关机 / 重启）
void LoginWindow::showSettingsDialog()
{
    QDialog dialog(this);
    dialog.setWindowTitle(translate("settings"));
    // 高度比原来更高以容纳更多设置项；上限跟随屏幕高度，避免窗口超高被裁掉
    // （kiosk 下窗口不可移动，一旦超出屏幕高度底部按钮将无法点击）
    const int availableHeight = screen()->availableGeometry().height();
    dialog.setFixedSize(480, qBound(640, availableHeight - 60, 800));
    // 说明：曾用"无边框 + 透明背景"给弹窗做圆角，但在瘦客户机上
    // （cage + Wayland + 软件渲染）该 surface 始终不会被合成器 expose，窗口
    // 完全显示不出来，故恢复为普通窗口。
    // 样式表按 objectName 限定作用范围：样式表会级联到所有子控件，而 ping
    // 结果窗、QMessageBox 都以本弹窗为父对象，用 QDialog 通配会误伤它们
    dialog.setObjectName(QStringLiteral("settingsDialog"));
    dialog.setStyleSheet(
        "QDialog#settingsDialog {"
        "   background-color: #ffffff;"
        "}"
        "QDialog#settingsDialog QScrollArea {"
        "   background: transparent;"
        "   border: none;"
        "}"
        "QWidget#settingsContent {"
        "   background-color: transparent;"
        "}"
        "QFrame#settingsCard {"
        "   background-color: #f8fafc;"
        "   border: 1px solid #eef2f7;"
        "   border-radius: 10px;"
        "}"
        "QFrame#hSeparator {"
        "   color: #e2e8f0;"
        "   border: none;"
        "   background: #e2e8f0;"
        "   max-height: 1px;"
        "}"
        "QLabel#fieldLabel {"
        "   font-size: 13px;"
        "   color: #475569;"
        "}"
        "QScrollBar:vertical {"
        "   background: transparent;"
        "   width: 8px;"
        "   margin: 0px;"
        "}"
        "QScrollBar::handle:vertical {"
        "   background: #cbd5e1;"
        "   min-height: 30px;"
        "   border-radius: 4px;"
        "}"
        "QScrollBar::handle:vertical:hover {"
        "   background: #94a3b8;"
        "}"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {"
        "   height: 0px;"
        "}"
        "QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {"
        "   background: none;"
        "}"
    );

    // 外层布局：设置内容放入滚动区，底部按钮固定显示
    QVBoxLayout *outerLayout = new QVBoxLayout(&dialog);
    outerLayout->setContentsMargins(0, 0, 0, 0);
    outerLayout->setSpacing(0);

    QScrollArea *scrollArea = new QScrollArea(&dialog);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);
    scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scrollArea->viewport()->setAutoFillBackground(false);
    outerLayout->addWidget(scrollArea);

    QWidget *contentWidget = new QWidget();
    contentWidget->setObjectName("settingsContent");
    QVBoxLayout *mainLayout = new QVBoxLayout(contentWidget);
    mainLayout->setContentsMargins(28, 24, 20, 12);
    mainLayout->setSpacing(12);
    scrollArea->setWidget(contentWidget);

    // ===== 通用构建 helper =====
    // 分组卡片（浅灰圆角底，不带标题）
    auto makeCard = [&mainLayout]() {
        QFrame *card = new QFrame();
        card->setObjectName("settingsCard");
        QVBoxLayout *cardLay = new QVBoxLayout(card);
        cardLay->setContentsMargins(16, 12, 16, 14);
        cardLay->setSpacing(8);
        mainLayout->addWidget(card);
        return cardLay;
    };
    // 字段标签（统一最小宽度，保证各卡片控件纵向对齐）
    auto fieldLabel = [](const QString &text) {
        QLabel *label = new QLabel(text);
        label->setObjectName("fieldLabel");
        label->setMinimumWidth(110);
        return label;
    };
    // 字段行：左标签 + 右侧控件占满剩余宽度
    auto addFieldRow = [](QVBoxLayout *cardLay, QWidget *label, QWidget *control) {
        QHBoxLayout *row = new QHBoxLayout();
        row->setSpacing(12);
        row->addWidget(label);
        row->addWidget(control, 1);
        cardLay->addLayout(row);
    };
    // 输入/选择控件统一样式
    QString controlStyle = (
        "QLineEdit, QComboBox, QDateEdit, QTimeEdit {"
        "   background-color: white;"
        "   border: 1px solid #dbe3ec;"
        "   border-radius: 6px;"
        "   padding: 8px 10px;"
        "   font-size: 13px;"
        "   color: #334155;"
        "}"
        "QLineEdit:disabled {"
        "   background-color: #f1f5f9;"
        "   color: #94a3b8;"
        "}"
        "QComboBox:disabled {"
        "   background-color: #f1f5f9;"
        "   color: #94a3b8;"
        "}"
        "QComboBox::drop-down, QDateEdit::drop-down, QTimeEdit::drop-down {"
        "   border: none;"
        "   width: 22px;"
        "}"
        "QDateEdit::up-button, QDateEdit::down-button,"
        "QTimeEdit::up-button, QTimeEdit::down-button {"
        "   width: 14px;"
        "}"
    );
    // 勾选框统一样式（SSH / NTP 开关）
    QString checkStyle = (
        "QCheckBox {"
        "   font-size: 13px;"
        "   color: #334155;"
        "   spacing: 8px;"
        "}"
        "QCheckBox::indicator {"
        "   width: 18px;"
        "   height: 18px;"
        "   border: 2px solid #cbd5e1;"
        "   border-radius: 4px;"
        "   background-color: white;"
        "}"
        "QCheckBox::indicator:checked {"
        "   background-color: #3b82f6;"
        "   border-color: #3b82f6;"
        "}"
    );
    // 单选框统一样式
    QString radioStyle = (
        "QRadioButton {"
        "   font-size: 13px;"
        "   color: #334155;"
        "   spacing: 6px;"
        "}"
    );
    // 横向滑条统一样式（亮度 / 音量 / 麦克风）
    QString sliderStyle = (
        "QSlider::groove:horizontal {"
        "   height: 4px;"
        "   background: #e2e8f0;"
        "   border-radius: 2px;"
        "}"
        "QSlider::sub-page:horizontal {"
        "   background: #3b82f6;"
        "   border-radius: 2px;"
        "}"
        "QSlider::handle:horizontal {"
        "   width: 16px;"
        "   height: 16px;"
        "   margin: -6px 0;"
        "   border-radius: 8px;"
        "   background: white;"
        "   border: 1px solid #cbd5e1;"
        "}"
        "QSlider::handle:horizontal:hover {"
        "   background: #3b82f6;"
        "   border-color: #3b82f6;"
        "}"
    );
    // 卡片内细分隔线
    auto addSeparator = [](QVBoxLayout *cardLay) {
        QFrame *sep = new QFrame();
        sep->setObjectName("hSeparator");
        sep->setFrameShape(QFrame::HLine);
        cardLay->addSpacing(2);
        cardLay->addWidget(sep);
        cardLay->addSpacing(2);
    };

    // ===== 通用（语言） =====
    QVBoxLayout *generalCard = makeCard();

    QComboBox *languageCombo = new QComboBox();
    languageCombo->addItem("English", "en_US");
    languageCombo->addItem("\xE4\xB8\xAD\xE6\x96\x87", "zh_CN");
    languageCombo->addItem("\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87", "zh_TW");
    languageCombo->addItem("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "ja_JP");
    languageCombo->setStyleSheet(controlStyle);
    int languageIndex = languageCombo->findData(m_currentLanguage);
    languageCombo->setCurrentIndex(languageIndex >= 0 ? languageIndex : 0);
    connect(languageCombo, &QComboBox::currentIndexChanged, &dialog,
            [this, languageCombo](int) {
                updateLanguage(languageCombo->currentData().toString());
            });
    addFieldRow(generalCard, fieldLabel(translate("language")), languageCombo);

    // ===== 网络设置（基于 NetworkManager） =====
    QVBoxLayout *netCard = makeCard();

    // 网卡列表与当前配置都由后台探测回填（nmcli 调用较多，不能放 UI 线程）
    QStringList wiredDevices;
    QString targetConnection;      // 选中网卡对应的 NM 连接名；为空时应用阶段新建专属连接
    Ipv4Config savedConfig;        // 连接配置里保存的静态值
    Ipv4Config liveConfig;         // 设备当前实际生效的地址（DHCP 展示用）
    bool fillingFromProbe = false; // 探测回填期间抑制下拉的切换回调

    QComboBox *deviceCombo = new QComboBox();
    deviceCombo->setStyleSheet(controlStyle);
    deviceCombo->setEnabled(false); // 探测回填后再开放
    addFieldRow(netCard, fieldLabel(translate("network_interface")), deviceCombo);

    QHBoxLayout *modeRow = new QHBoxLayout();
    modeRow->setSpacing(24);
    QRadioButton *dhcpRadio = new QRadioButton(translate("dhcp"));
    QRadioButton *staticRadio = new QRadioButton(translate("static_ip"));
    dhcpRadio->setStyleSheet(radioStyle);
    staticRadio->setStyleSheet(radioStyle);
    dhcpRadio->setChecked(true);
    modeRow->addWidget(dhcpRadio);
    modeRow->addWidget(staticRadio);
    modeRow->addStretch();
    netCard->addLayout(modeRow);

    // 静态 IP 配置（默认 DHCP，选择静态后可用）
    QLineEdit *ipEdit = new QLineEdit();
    QComboBox *prefixCombo = new QComboBox();
    for (int bits = 32; bits >= 8; --bits)
        prefixCombo->addItem(prefixToMask(bits), QString::number(bits));
    prefixCombo->setCurrentIndex(prefixCombo->findData("24"));
    QLineEdit *gatewayEdit = new QLineEdit();
    QLineEdit *dnsEdit = new QLineEdit();
    QList<QWidget*> staticWidgets = { ipEdit, prefixCombo, gatewayEdit, dnsEdit };
    for (QWidget *widget : staticWidgets)
        widget->setStyleSheet(controlStyle);

    addFieldRow(netCard, fieldLabel(translate("ip_address")), ipEdit);
    addFieldRow(netCard, fieldLabel(translate("subnet_mask")), prefixCombo);
    addFieldRow(netCard, fieldLabel(translate("gateway")), gatewayEdit);
    addFieldRow(netCard, fieldLabel(translate("dns_server")), dnsEdit);

    // DHCP / 静态 IP 切换时启用或禁用静态配置控件。
    // DHCP 模式下字段展示设备实时值，未获取到地址时保持真正为空，因此仅在可编辑（静态）时
    // 显示示例占位提示。
    auto updateStaticWidgets = [&](bool enabled) {
        for (QWidget *widget : staticWidgets)
            widget->setEnabled(enabled);
        ipEdit->setPlaceholderText(enabled ? QStringLiteral("192.168.1.100") : QString());
        gatewayEdit->setPlaceholderText(enabled ? QStringLiteral("192.168.1.1") : QString());
        dnsEdit->setPlaceholderText(enabled ? QStringLiteral("223.5.5.5") : QString());
    };
    connect(dhcpRadio, &QRadioButton::toggled, &dialog, [&updateStaticWidgets](bool checked) {
        updateStaticWidgets(!checked);
    });
    updateStaticWidgets(false);

    // 按当前模式回填 IP / 掩码 / 网关 / DNS：
    //   DHCP —— 展示设备实际生效（live）的地址，未激活或无地址时留空
    //   静态 —— 展示连接配置里保存的静态值
    // 两个快照都在后台探测里一次性取好，切换模式时无需再起进程
    auto fillFields = [&]() {
        const Ipv4Config config = dhcpRadio->isChecked() ? liveConfig : savedConfig;
        ipEdit->setText(config.address);
        gatewayEdit->setText(config.gateway);
        dnsEdit->setText(config.dns);
        const int prefixIndex =
            prefixCombo->findData(config.prefix.isEmpty() ? QStringLiteral("24")
                                                          : config.prefix);
        prefixCombo->setCurrentIndex(prefixIndex >= 0 ? prefixIndex
                                                      : prefixCombo->findData("24"));
    };

    // 用后台探测到的 savedConfig 把选中网卡的配置回显到界面
    auto loadDeviceConfig = [&]() {
        const QString device = deviceCombo->currentData().toString();
        if (device.isEmpty()) {
            dhcpRadio->setChecked(true);
            ipEdit->clear();
            gatewayEdit->clear();
            dnsEdit->clear();
            prefixCombo->setCurrentIndex(prefixCombo->findData("24"));
            updateStaticWidgets(false);
            return;
        }
        dhcpRadio->setChecked(savedConfig.dhcp);
        staticRadio->setChecked(!savedConfig.dhcp);
        updateStaticWidgets(!savedConfig.dhcp);
        fillFields();
    };

    // 手动切换 DHCP / 静态时同步刷新四个字段的显示内容
    connect(dhcpRadio, &QRadioButton::toggled, &dialog, [&fillFields](bool) { fillFields(); });

    // 切换网卡：后台重新读取该网卡的 NM 配置，完成后回填（期间下拉可继续操作）
    connect(deviceCombo, &QComboBox::currentIndexChanged, &dialog, [&](int) {
        if (fillingFromProbe)
            return;
        const QString device = deviceCombo->currentData().toString();
        ipEdit->clear();
        gatewayEdit->clear();
        dnsEdit->clear();

        auto *watcher = new QFutureWatcher<SettingsProbe>(&dialog);
        QObject::connect(watcher, &QFutureWatcher<SettingsProbe>::finished, &dialog,
                         [&, watcher, device]() {
            const SettingsProbe result = watcher->result();
            watcher->deleteLater();
            // 等待期间用户又切了别的网卡：丢弃这次结果
            if (deviceCombo->currentData().toString() != device)
                return;
            targetConnection = result.targetConnection;
            savedConfig = result.savedConfig;
            liveConfig = result.liveConfig;
            loadDeviceConfig();
        });
        const int deviceCount = wiredDevices.size();
        watcher->setFuture(QtConcurrent::run([device, deviceCount]() {
            SettingsProbe result;
            gatherNetworkProbe(device, deviceCount, &result);
            return result;
        }));
    });

    addSeparator(netCard);

    // ===== Ping 连通性测试 =====
    // 支持「一直 ping」（不带 -c，持续发送，需手动停止）与自定义包大小（-s，ICMP 载荷字节数）
    QLineEdit *pingEdit = new QLineEdit();
    pingEdit->setStyleSheet(controlStyle);
    // 记住上次测试过的地址
    pingEdit->setText(QSettings("VDIClient", "Login").value("pingHost", "").toString());
    QPushButton *pingButton = new QPushButton(translate("test"));
    pingButton->setCursor(Qt::PointingHandCursor);
    pingButton->setStyleSheet(
        "QPushButton {"
        "   background-color: #3b82f6;"
        "   color: white;"
        "   border: none;"
        "   border-radius: 6px;"
        "   padding: 8px 16px;"
        "   font-size: 13px;"
        "   font-weight: bold;"
        "}"
        "QPushButton:hover {"
        "   background-color: #2563eb;"
        "}"
    );
    QHBoxLayout *pingRow = new QHBoxLayout();
    pingRow->setSpacing(12);
    pingRow->addWidget(fieldLabel(translate("ping_test")));
    pingRow->addWidget(pingEdit, 1);
    pingRow->addWidget(pingButton);
    netCard->addLayout(pingRow);

    // 包大小与「一直 ping」开关
    QLineEdit *packetSizeEdit = new QLineEdit(QStringLiteral("56"));
    packetSizeEdit->setValidator(new QIntValidator(1, 65500, packetSizeEdit));
    packetSizeEdit->setFixedWidth(90);
    packetSizeEdit->setStyleSheet(controlStyle);
    QCheckBox *continuousCheck = new QCheckBox(translate("continuous_ping"));
    continuousCheck->setStyleSheet(checkStyle);
    QHBoxLayout *pingOptRow = new QHBoxLayout();
    pingOptRow->setSpacing(12);
    pingOptRow->addWidget(fieldLabel(translate("packet_size")));
    pingOptRow->addWidget(packetSizeEdit);
    pingOptRow->addWidget(continuousCheck);
    pingOptRow->addStretch();
    netCard->addLayout(pingOptRow);

    // 点击「测试」立即弹出结果窗口，ping 输出实时写入窗口
    connect(pingButton, &QPushButton::clicked, &dialog, [&]() {
        const QString host = pingEdit->text().trimmed();
        if (host.isEmpty()) {
            QMessageBox::warning(&dialog, translate("ping_test"), translate("ping_enter_host"));
            return;
        }
        const int packetSize = packetSizeEdit->text().toInt();
        if (packetSize < 1) {
            QMessageBox::warning(&dialog, translate("ping_test"),
                                 translate("invalid_packet_size"));
            return;
        }
        // 记住本次测试的地址，下次打开设置页自动回填
        QSettings("VDIClient", "Login").setValue("pingHost", host);
        const bool continuous = continuousCheck->isChecked();

        QStringList args;
        if (!continuous)
            args << QStringLiteral("-c") << QStringLiteral("4");
        args << QStringLiteral("-W") << QStringLiteral("1") << QStringLiteral("-s")
             << QString::number(packetSize) << host;

        QDialog resultDialog(&dialog);
        resultDialog.setWindowTitle(translate("ping_test"));
        resultDialog.setMinimumSize(560, 380);

        QVBoxLayout *resultLayout = new QVBoxLayout(&resultDialog);
        resultLayout->setContentsMargins(16, 16, 16, 16);
        resultLayout->setSpacing(10);

        QLabel *statusLabel = new QLabel(translate("testing"));
        statusLabel->setStyleSheet(
            "QLabel { font-size: 14px; font-weight: bold; color: #334155; }");
        resultLayout->addWidget(statusLabel);

        QPlainTextEdit *outputView = new QPlainTextEdit();
        outputView->setReadOnly(true);
        outputView->setStyleSheet(
            "QPlainTextEdit {"
            "   background-color: #f8fafc;"
            "   color: #334155;"
            "   border: 1px solid #e2e8f0;"
            "   border-radius: 6px;"
            "   font-family: monospace;"
            "   font-size: 12px;"
            "   padding: 6px;"
            "}");
        resultLayout->addWidget(outputView, 1);

        // 连续 ping 时按钮为「停止」；单次 ping 运行中先禁用，结束后变为「关闭」
        QPushButton *actionButton = new QPushButton(continuous ? translate("stop_ping")
                                                              : translate("close"));
        actionButton->setCursor(Qt::PointingHandCursor);
        actionButton->setEnabled(continuous);
        actionButton->setStyleSheet(
            "QPushButton {"
            "   background-color: #3b82f6;"
            "   color: white;"
            "   border: none;"
            "   border-radius: 6px;"
            "   padding: 8px 20px;"
            "   font-size: 13px;"
            "   font-weight: bold;"
            "}"
            "QPushButton:hover {"
            "   background-color: #2563eb;"
            "}"
            "QPushButton:disabled {"
            "   background-color: #cbd5e1;"
            "}");
        QHBoxLayout *buttonRow = new QHBoxLayout();
        buttonRow->addStretch();
        buttonRow->addWidget(actionButton);
        resultLayout->addLayout(buttonRow);

        QProcess *proc = new QProcess(&resultDialog);
        // 固定 LC_ALL=C，避免不同语言环境下 ping 的统计行格式不一致
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
        proc->setProcessEnvironment(env);

        QString buffer;
        auto appendOutput = [&buffer, outputView](const QString &text) {
            buffer += text;
            outputView->moveCursor(QTextCursor::End);
            outputView->insertPlainText(text);
        };

        connect(actionButton, &QPushButton::clicked, &resultDialog, [&, proc]() {
            if (proc->state() != QProcess::Running) {
                resultDialog.accept();
                return;
            }
            // 停止：发 SIGINT 让 ping 输出统计信息后退出，结果保留在窗口内
            proc->disconnect(&resultDialog);
            actionButton->setEnabled(false);
            ::kill(static_cast<pid_t>(proc->processId()), SIGINT);
            if (!proc->waitForFinished(1000)) {
                proc->kill();
                proc->waitForFinished(1000);
            }
            appendOutput(QString::fromUtf8(proc->readAllStandardOutput()));
            statusLabel->setText(buffer.contains(QStringLiteral("bytes from"))
                                     ? translate("ping_success")
                                     : translate("ping_failed"));
            actionButton->setText(translate("close"));
            actionButton->setEnabled(true);
        });
        connect(proc, &QProcess::readyReadStandardOutput, &resultDialog,
                [proc, &appendOutput]() {
                    appendOutput(QString::fromUtf8(proc->readAllStandardOutput()));
                });
        connect(proc, &QProcess::readyReadStandardError, &resultDialog,
                [proc, &appendOutput]() {
                    appendOutput(QString::fromUtf8(proc->readAllStandardError()));
                });
        connect(proc, &QProcess::errorOccurred, &resultDialog, [&, proc](QProcess::ProcessError) {
            appendOutput(proc->errorString() + QLatin1Char('\n'));
            statusLabel->setText(translate("ping_failed"));
            actionButton->setText(translate("close"));
            actionButton->setEnabled(true);
        });
        connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), &resultDialog,
                [&, proc](int exitCode, QProcess::ExitStatus) {
                    appendOutput(QString::fromUtf8(proc->readAllStandardOutput()));
                    statusLabel->setText(exitCode == 0 ? translate("ping_success")
                                                       : translate("ping_failed"));
                    actionButton->setText(translate("close"));
                    actionButton->setEnabled(true);
                });

        proc->start(QStringLiteral("ping"), args);
        resultDialog.exec();
    });

    // ===== SSH 远程服务 =====
    QVBoxLayout *sshCard = makeCard();

    QCheckBox *sshCheckBox = new QCheckBox(translate("enable_ssh"));
    sshCheckBox->setStyleSheet(checkStyle);
    sshCheckBox->setEnabled(false); // 探测回填后再开放
    // 打开时的 sshd 状态，用来判断「应用」时是否真的需要改动；由后台探测回填
    bool sshStateOnOpen = false;
    sshCard->addWidget(sshCheckBox);

    // ===== 显示设置 =====
    QVBoxLayout *displayCard = makeCard();

    QComboBox *resolutionCombo = new QComboBox();
    resolutionCombo->setStyleSheet(controlStyle);
    resolutionCombo->setEnabled(false); // 探测回填后再按结果开放

    // 输出模式列表由后台探测（wlr-randr）回填
    OutputInfo displayOutput;
    QString currentSizeOnOpen;
    QString currentTransformOnOpen;

    addFieldRow(displayCard, fieldLabel(translate("screen_resolution")), resolutionCombo);

    // 屏幕旋转：界面按顺时针理解，而 wlr-randr / DRM 的 90 是逆时针，
    // 所以 90° 要下发 270、270° 要下发 90
    QComboBox *rotationCombo = new QComboBox();
    rotationCombo->addItem("0\xC2\xB0", QStringLiteral("normal"));
    rotationCombo->addItem("90\xC2\xB0", QStringLiteral("270"));
    rotationCombo->addItem("180\xC2\xB0", QStringLiteral("180"));
    rotationCombo->addItem("270\xC2\xB0", QStringLiteral("90"));
    rotationCombo->setStyleSheet(controlStyle);
    rotationCombo->setEnabled(false); // 探测回填后再按结果开放

    addFieldRow(displayCard, fieldLabel(translate("screen_rotation")), rotationCombo);

    // 亮度调节：内置屏走 brightnessctl（sysfs 背光），外接屏走 ddcutil（DDC/CI）。
    // 探测到什么就纳入什么，同一个滑块一起下发；探测不到、或读不到当前值时禁用，
    // 避免给出一个点了没用、或会误改的控件。
    QList<BrightnessTarget> brightnessTargets; // 由后台探测回填
    int brightnessValueOnOpen = -1;            // 由后台探测回填

    QHBoxLayout *brightnessRow = new QHBoxLayout();
    brightnessRow->setSpacing(12);
    QSlider *brightnessSlider = new QSlider(Qt::Horizontal);
    brightnessSlider->setRange(0, 100);
    brightnessSlider->setStyleSheet(sliderStyle);
    QLabel *brightnessValue = new QLabel();
    brightnessValue->setObjectName("fieldLabel");
    brightnessValue->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    brightnessValue->setFixedWidth(44);
    connect(brightnessSlider, &QSlider::valueChanged, brightnessValue,
            [brightnessValue](int value) {
                brightnessValue->setText(QStringLiteral("%1%").arg(value));
            });

    brightnessSlider->setEnabled(false); // 探测回填后再按结果开放

    brightnessRow->addWidget(fieldLabel(translate("brightness")));
    brightnessRow->addWidget(brightnessSlider, 1);
    brightnessRow->addWidget(brightnessValue);
    displayCard->addLayout(brightnessRow);

    // ===== 声音 =====
    // 经 wpctl 控制默认输出的音量/静音与默认输入的麦克风增益/静音。
    // 界面百分比线性映射到 wpctl 的线性因子；改动实时下发（防抖），无需点应用。
    QVBoxLayout *audioCard = makeCard();

    const QString sinkTarget = QLatin1String(kWpSink);
    const QString sourceTarget = QLatin1String(kWpSource);
    // 当前音量/静音态由后台探测回填

    // 防抖结束后下发；成功后记下选择供开机重放，失败就禁用该组控件并提示一次，
    // 避免拖动过程中反复弹窗
    auto applyAudio = [&](const QString &target, QSlider *slider, QCheckBox *muteBox) {
        QString err;
        if (!setWpctlVolume(target, slider->value(), &err)
            || !setWpctlMute(target, muteBox->isChecked(), &err)) {
            slider->setEnabled(false);
            muteBox->setEnabled(false);
            QMessageBox::warning(&dialog, translate("audio_settings"),
                                 translate("apply_audio_failed") + "\n" + err);
            return;
        }

        const bool isSink = (target == QLatin1String(kWpSink));
        saveSettingValue(isSink ? kAudioVolumeKey : kAudioMicKey,
                         QString::number(slider->value()));
        saveSettingValue(isSink ? kAudioVolumeMutedKey : kAudioMicMutedKey,
                         muteBox->isChecked() ? QStringLiteral("1") : QStringLiteral("0"));
    };

    // 输出音量 + 静音
    QHBoxLayout *volumeRow = new QHBoxLayout();
    volumeRow->setSpacing(12);
    QSlider *volumeSlider = new QSlider(Qt::Horizontal);
    volumeSlider->setRange(0, 100);
    volumeSlider->setStyleSheet(sliderStyle);
    QLabel *volumeValue = new QLabel();
    volumeValue->setObjectName("fieldLabel");
    volumeValue->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    volumeValue->setFixedWidth(44);
    connect(volumeSlider, &QSlider::valueChanged, volumeValue,
            [volumeValue](int value) {
                volumeValue->setText(QStringLiteral("%1%").arg(value));
            });
    QCheckBox *volumeMuteBox = new QCheckBox(translate("mute"));
    volumeMuteBox->setStyleSheet(checkStyle);

    // 当前值/静音态由后台探测回填；下发逻辑先接好，控件初始禁用避免误触
    volumeSlider->setEnabled(false);
    volumeMuteBox->setEnabled(false);

    QTimer *volumeTimer = new QTimer(&dialog);
    volumeTimer->setSingleShot(true);
    volumeTimer->setInterval(120);
    connect(volumeTimer, &QTimer::timeout, &dialog,
            [&]() { applyAudio(sinkTarget, volumeSlider, volumeMuteBox); });
    connect(volumeSlider, &QSlider::valueChanged, &dialog,
            [volumeTimer](int) { volumeTimer->start(); });
    connect(volumeMuteBox, &QCheckBox::toggled, &dialog,
            [volumeTimer](bool) { volumeTimer->start(); });

    volumeRow->addWidget(fieldLabel(translate("volume")));
    volumeRow->addWidget(volumeSlider, 1);
    volumeRow->addWidget(volumeValue);
    volumeRow->addWidget(volumeMuteBox);
    audioCard->addLayout(volumeRow);

    // 麦克风增益 + 静音
    QHBoxLayout *micRow = new QHBoxLayout();
    micRow->setSpacing(12);
    QSlider *micSlider = new QSlider(Qt::Horizontal);
    micSlider->setRange(0, 100);
    micSlider->setStyleSheet(sliderStyle);
    QLabel *micValue = new QLabel();
    micValue->setObjectName("fieldLabel");
    micValue->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    micValue->setFixedWidth(44);
    connect(micSlider, &QSlider::valueChanged, micValue,
            [micValue](int value) {
                micValue->setText(QStringLiteral("%1%").arg(value));
            });
    QCheckBox *micMuteBox = new QCheckBox(translate("mute"));
    micMuteBox->setStyleSheet(checkStyle);

    micSlider->setEnabled(false);
    micMuteBox->setEnabled(false);

    QTimer *micTimer = new QTimer(&dialog);
    micTimer->setSingleShot(true);
    micTimer->setInterval(120);
    connect(micTimer, &QTimer::timeout, &dialog,
            [&]() { applyAudio(sourceTarget, micSlider, micMuteBox); });
    connect(micSlider, &QSlider::valueChanged, &dialog,
            [micTimer](int) { micTimer->start(); });
    connect(micMuteBox, &QCheckBox::toggled, &dialog,
            [micTimer](bool) { micTimer->start(); });

    micRow->addWidget(fieldLabel(translate("microphone")));
    micRow->addWidget(micSlider, 1);
    micRow->addWidget(micValue);
    micRow->addWidget(micMuteBox);
    audioCard->addLayout(micRow);

    // ===== 日期与时间 =====
    // 经 timedatectl 改时区/时间/NTP，权限由随包 polkit 规则放行；
    // NTP 开启时手动改时间没有意义（会被立刻纠正），故禁用日期/时间。
    QVBoxLayout *dateTimeCard = makeCard();

    TimeInfo timeInfo;         // 由后台探测回填
    bool timeReadable = false; // 由后台探测回填

    // 时区：填入系统完整列表（约 600 项），可编辑 + 补全框便于检索
    QComboBox *timeZoneCombo = new QComboBox();
    timeZoneCombo->setEditable(true);
    timeZoneCombo->setInsertPolicy(QComboBox::NoInsert);
    timeZoneCombo->setStyleSheet(controlStyle);
    timeZoneCombo->setEnabled(false); // 探测回填后再开放
    {
        QCompleter *completer = new QCompleter(timeZoneCombo->model(), timeZoneCombo);
        completer->setCaseSensitivity(Qt::CaseInsensitive);
        completer->setFilterMode(Qt::MatchContains);
        timeZoneCombo->setCompleter(completer);
        // 从补全列表里选中时，把下拉的 currentIndex 也同步过去
        connect(completer, QOverload<const QString &>::of(&QCompleter::activated),
                timeZoneCombo, [timeZoneCombo](const QString &text) {
                    const int index = timeZoneCombo->findText(text);
                    if (index >= 0)
                        timeZoneCombo->setCurrentIndex(index);
                });
    }
    // 回显当前时区（在后台探测回填时完成）
    addFieldRow(dateTimeCard, fieldLabel(translate("time_zone")), timeZoneCombo);

    // 日期
    QDateEdit *dateEdit = new QDateEdit(QDate::currentDate());
    dateEdit->setDisplayFormat("yyyy-MM-dd");
    dateEdit->setCalendarPopup(true);
    dateEdit->setStyleSheet(controlStyle);
    addFieldRow(dateTimeCard, fieldLabel(translate("date")), dateEdit);

    // 时间
    QTimeEdit *timeEdit = new QTimeEdit(QTime::currentTime());
    timeEdit->setDisplayFormat("HH:mm:ss");
    timeEdit->setStyleSheet(controlStyle);
    addFieldRow(dateTimeCard, fieldLabel(translate("time")), timeEdit);

    // 弹窗打开时的日期时间快照，用于判断用户是否真的改过（不拿"现在"去比，
    // 否则每次点应用都会被判成"改过"）
    const QDateTime dateTimeOnOpen(dateEdit->date(), timeEdit->time());

    addSeparator(dateTimeCard);

    // 启用 NTP：本机没有 NTP 服务时该开关无意义，置灰（状态由后台探测回填）
    QCheckBox *ntpCheckBox = new QCheckBox(translate("enable_ntp"));
    ntpCheckBox->setStyleSheet(checkStyle);
    ntpCheckBox->setEnabled(false);
    dateTimeCard->addWidget(ntpCheckBox);

    // 自定义 NTP 服务器：留空使用系统默认，占位符直接提示系统默认地址；
    // 改动与 NTP 开关无关，开 NTP 时才真正生效，实际落盘由随包的 root .path 单元完成。
    QLineEdit *ntpServerEdit = new QLineEdit();
    ntpServerEdit->setStyleSheet(controlStyle);
    ntpServerEdit->setEnabled(false);
    QString ntpServerOnOpen; // 打开时的自定义地址，由后台探测回填
    QLabel *ntpServerLabel = fieldLabel(translate("ntp_server"));
    addFieldRow(dateTimeCard, ntpServerLabel, ntpServerEdit);

    // NTP 未开启时不显示该行（探测回填前先隐藏）
    ntpServerLabel->setVisible(false);
    ntpServerEdit->setVisible(false);

    // NTP 开启时手动设置时间无意义，禁用日期/时间两个控件
    dateEdit->setEnabled(false);
    timeEdit->setEnabled(false);
    connect(ntpCheckBox, &QCheckBox::toggled, &dialog,
            [dateEdit, timeEdit, ntpServerLabel, ntpServerEdit](bool checked) {
                dateEdit->setEnabled(!checked);
                timeEdit->setEnabled(!checked);
                ntpServerLabel->setVisible(checked);
                ntpServerEdit->setVisible(checked);
            });

    // 硬件信息：CPU / 内存 / 硬盘，各占一行（只读展示）
    auto infoValue = [](const QString &text) {
        QLabel *label = new QLabel(text);
        label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        label->setStyleSheet(QStringLiteral("QLabel { font-size: 13px; color: #334155; }"));
        return label;
    };
    QVBoxLayout *hardwareCard = makeCard();
    // 硬件信息由后台探测回填（CPU/内存读 /proc，硬盘读 lsblk）
    QLabel *cpuValueLabel = infoValue(QString());
    QLabel *memValueLabel = infoValue(QString());
    QLabel *diskValueLabel = infoValue(QString());
    addFieldRow(hardwareCard, fieldLabel(translate("cpu")), cpuValueLabel);
    addFieldRow(hardwareCard, fieldLabel(translate("memory")), memValueLabel);
    addFieldRow(hardwareCard, fieldLabel(translate("disk")), diskValueLabel);

    // 客户端版本：thinos 版本号
    QVBoxLayout *versionCard = makeCard();
    addFieldRow(versionCard, fieldLabel(QStringLiteral("thinos") + translate("client_version")),
                infoValue(QStringLiteral(APP_VERSION)));

    mainLayout->addStretch();

    // ---------- 底部按钮 ----------
    QHBoxLayout *bottomLayout = new QHBoxLayout();
    bottomLayout->setSpacing(15);

    QPushButton *applyButton = new QPushButton(translate("apply"));
    applyButton->setStyleSheet(
        "QPushButton {"
        "   background-color: qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #3b82f6, stop:1 #2563eb);"
        "   color: white;"
        "   border: none;"
        "   border-radius: 6px;"
        "   font-size: 14px;"
        "   font-weight: bold;"
        "   padding: 10px 30px;"
        "}"
        "QPushButton:hover {"
        "   background-color: qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #2563eb, stop:1 #1d4ed8);"
        "}"
    );
    QPushButton *cancelButton = new QPushButton(translate("cancel"));
    cancelButton->setStyleSheet(
        "QPushButton {"
        "   background-color: #e2e8f0;"
        "   color: #4a5568;"
        "   border: none;"
        "   border-radius: 6px;"
        "   font-size: 14px;"
        "   padding: 10px 30px;"
        "}"
        "QPushButton:hover {"
        "   background-color: #cbd5e1;"
        "}"
    );

    bottomLayout->addStretch();
    bottomLayout->addWidget(applyButton);
    bottomLayout->addWidget(cancelButton);

    // 底部按钮固定在最下方（不随内容滚动）
    bottomLayout->setContentsMargins(28, 12, 20, 16);
    outerLayout->addLayout(bottomLayout);

    connect(cancelButton, &QPushButton::clicked, &dialog, &QDialog::reject);

    // 分辨率与旋转：cage 都没有对应参数，经 wlr-randr（wlr-output-management 协议）下发。
    // 只下发变化的那一项，两项合并成一次调用；失败弹错并保留窗口，便于改回。
    auto applyDisplayConfig = [&]() -> bool {
        if (displayOutput.name.isEmpty())
            return true;

        const QString mode = resolutionCombo->currentData().toString();
        const QString transform = rotationCombo->currentData().toString();
        const QString modeArg = (mode == currentSizeOnOpen) ? QString() : mode;
        const QString transformArg =
            (transform == currentTransformOnOpen) ? QString() : transform;
        if (modeArg.isEmpty() && transformArg.isEmpty())
            return true;

        QString displayError;
        if (!applyOutputConfig(displayOutput.name, modeArg, transformArg, &displayError)) {
            QMessageBox::warning(&dialog, translate("display_settings"),
                                 translate("apply_display_failed") + "\n" + displayError);
            return false;
        }

        // 记下来，供下次启动套用（cage 自己不会保存）
        if (!modeArg.isEmpty())
            saveSettingValue(kDisplayResolutionKey, modeArg);
        if (!transformArg.isEmpty())
            saveSettingValue(kDisplayTransformKey, transformArg);
        return true;
    };

    // 亮度：内置屏与外接屏的目标一起下发，与分辨率/旋转互不影响；
    // 探测不到目标、或用户没调过就跳过
    auto applyBrightnessConfig = [&]() -> bool {
        if (!brightnessSlider->isEnabled())
            return true;

        const int percent = brightnessSlider->value();
        if (percent == brightnessValueOnOpen)
            return true;

        QString brightnessError;
        if (!applyBrightness(brightnessTargets, percent, &brightnessError)) {
            QMessageBox::warning(&dialog, translate("display_settings"),
                                 translate("apply_brightness_failed") + "\n" + brightnessError);
            return false;
        }

        // 记下来，供下次启动套用
        saveSettingValue(kDisplayBrightnessKey, QString::number(percent));
        return true;
    };

    // 时区/时间/NTP：都只在用户改动过时才下发，失败弹错不关窗。
    // 顺序上先关 NTP 再设时间——NTP 开着时 set-time 会被直接拒绝。
    auto applyDateTimeConfig = [&]() -> bool {
        if (!timeReadable)
            return true;

        QString timeError;
        auto fail = [&]() {
            QMessageBox::warning(&dialog, translate("date_time_settings"),
                                 translate("apply_datetime_failed") + "\n" + timeError);
            return false;
        };

        // 自定义 NTP 服务器：只在用户改动过时写请求文件（空 = 回系统默认）
        const QString server = ntpServerEdit->text().trimmed();
        if (server != ntpServerOnOpen) {
            if (!server.isEmpty() && !isValidNtpServer(server)) {
                timeError = translate("invalid_ntp_server");
                return fail();
            }
            if (!writeNtpServerRequest(server, &timeError))
                return fail();
        }

        if (ntpCheckBox->isChecked() != timeInfo.ntp
            && !setNtpEnabled(ntpCheckBox->isChecked(), &timeError))
            return fail();

        QString zone = timeZoneCombo->currentText().trimmed();
        const int zoneIndex = timeZoneCombo->findText(zone);
        if (zoneIndex >= 0)
            zone = timeZoneCombo->itemText(zoneIndex);
        if (!zone.isEmpty() && zone != timeInfo.timeZone
            && !setTimeZone(zone, &timeError))
            return fail();

        // 手动改时间只在 NTP 关闭时才有意义
        if (!ntpCheckBox->isChecked()) {
            const QDateTime target(dateEdit->date(), timeEdit->time());
            if (target != dateTimeOnOpen && !setDateTime(target, &timeError))
                return fail();
        }
        return true;
    };

    // 应用：SSH 服务与网络配置互不影响，SSH 状态有变化就先落 SSH
    // （勾选 = 立即启动并开机自启；取消 = 立即停止并取消自启）
    connect(applyButton, &QPushButton::clicked, &dialog, [&]() {
        if (sshCheckBox->isChecked() != sshStateOnOpen) {
            QString sshError;
            if (!setSshServiceEnabled(sshCheckBox->isChecked(), &sshError)) {
                QMessageBox::warning(&dialog, translate("ssh_service"),
                                     translate("apply_ssh_failed") + "\n" + sshError);
                return;
            }
        }

        const QString device = deviceCombo->currentData().toString();
        if (device.isEmpty()) {
            if (applyDateTimeConfig() && applyBrightnessConfig() && applyDisplayConfig())
                dialog.accept();
            return;
        }

        Ipv4Config config;
        config.dhcp = dhcpRadio->isChecked();
        config.address = ipEdit->text().trimmed();
        config.prefix = prefixCombo->currentData().toString();
        config.gateway = gatewayEdit->text().trimmed();
        config.dns = dnsEdit->text().trimmed();

        if (!config.dhcp) {
            const QString invalidKey =
                validateStaticIpv4(config.address, config.prefix, config.gateway, config.dns);
            if (!invalidKey.isEmpty()) {
                QMessageBox::warning(&dialog, translate("network_settings"), translate(invalidKey));
                return;
            }
        }

        // 未定位到连接时新建该网卡的专属连接（不改动可能被共用的通配连接）
        QString connection = targetConnection;
        QString error;
        if (connection.isEmpty()) {
            connection = createDeviceConnection(device, &error);
            if (connection.isEmpty()) {
                QMessageBox::warning(&dialog, translate("network_settings"),
                                     translate("apply_network_failed") + "\n" + error);
                return;
            }
            targetConnection = connection;
        }

        if (!applyIpv4Config(connection, config, &error)) {
            QMessageBox::warning(&dialog, translate("network_settings"),
                                 translate("apply_network_failed") + "\n" + error);
            return;
        }

        // 日期时间/亮度/分辨率放最后：前面的校验失败时不至于先把这些系统设置改掉
        if (!applyDateTimeConfig() || !applyBrightnessConfig() || !applyDisplayConfig())
            return;

        dialog.accept();
    });

    // ---------- 后台探测回填 ----------
    // 控件已全部建好（初始为占位/禁用态）。系统状态的读取要起大量子进程，放到后台
    // 线程执行、结果回到 UI 线程再回填，避免打开弹窗前同步等待导致的数秒卡顿。
    auto applyProbe = [&](const SettingsProbe &probe) {
        // --- 网络 ---
        wiredDevices = probe.wiredDevices;
        targetConnection = probe.targetConnection;
        savedConfig = probe.savedConfig;
        liveConfig = probe.liveConfig;
        fillingFromProbe = true;
        deviceCombo->clear();
        for (const QString &device : wiredDevices)
            deviceCombo->addItem(device, device);
        if (wiredDevices.isEmpty())
            deviceCombo->addItem(translate("no_ethernet_device"), QString());
        const int deviceIndex = deviceCombo->findData(probe.selectedDevice);
        if (deviceIndex >= 0)
            deviceCombo->setCurrentIndex(deviceIndex);
        // 只有一张有线网卡时仍展示但置灰，让用户知道走的是哪张
        deviceCombo->setEnabled(wiredDevices.size() > 1);
        fillingFromProbe = false;
        loadDeviceConfig();

        // --- SSH ---
        sshCheckBox->setChecked(probe.sshEnabled);
        sshStateOnOpen = probe.sshEnabled;
        sshCheckBox->setEnabled(true);

        // --- 显示（分辨率 / 旋转） ---
        displayOutput = probe.displayOutput;
        // 每个分辨率只保留首次出现：wlr-randr --mode WxH 本身也是取列表里第一个匹配项，
        // 这样下拉项与实际会生效的模式一致
        QStringList listedSizes;
        QString currentSize;
        QString preferredSize;
        resolutionCombo->clear();
        for (const OutputMode &mode : displayOutput.modes) {
            if (mode.current)
                currentSize = mode.size;
            if (mode.preferred && preferredSize.isEmpty())
                preferredSize = mode.size;
            if (listedSizes.contains(mode.size))
                continue;
            listedSizes << mode.size;
            resolutionCombo->addItem(mode.label, mode.size);
        }
        // 跟随显示器 = 回到显示器首选模式
        if (!preferredSize.isEmpty())
            resolutionCombo->addItem(translate("resolution_follow_display"), preferredSize);
        currentSizeOnOpen = currentSize;
        const int resolutionIndex = resolutionCombo->findData(currentSize);
        if (resolutionIndex >= 0)
            resolutionCombo->setCurrentIndex(resolutionIndex);
        // 枚举不到输出（未装 wlr-randr / 合成器不支持该协议）时保持禁用
        resolutionCombo->setEnabled(!displayOutput.name.isEmpty());

        currentTransformOnOpen = displayOutput.transform;
        const int rotationIndex = rotationCombo->findData(currentTransformOnOpen);
        if (rotationIndex >= 0)
            rotationCombo->setCurrentIndex(rotationIndex);
        rotationCombo->setEnabled(!displayOutput.name.isEmpty());

        // --- 亮度 ---
        brightnessTargets = probe.brightnessTargets;
        brightnessSlider->setEnabled(probe.brightnessPercent >= 0);
        brightnessSlider->setValue(probe.brightnessPercent >= 0 ? probe.brightnessPercent : 100);
        brightnessValueOnOpen = brightnessSlider->value();

        // --- 声音（回填时阻断信号，避免触发下发） ---
        {
            QSignalBlocker volumeSliderBlocker(volumeSlider);
            QSignalBlocker volumeMuteBlocker(volumeMuteBox);
            QSignalBlocker micSliderBlocker(micSlider);
            QSignalBlocker micMuteBlocker(micMuteBox);
            volumeSlider->setValue(probe.sinkPercent >= 0 ? probe.sinkPercent : 80);
            volumeMuteBox->setChecked(probe.sinkMuted);
            micSlider->setValue(probe.sourcePercent >= 0 ? probe.sourcePercent : 100);
            micMuteBox->setChecked(probe.sourceMuted);
        }
        volumeValue->setText(QStringLiteral("%1%").arg(volumeSlider->value()));
        micValue->setText(QStringLiteral("%1%").arg(micSlider->value()));
        volumeSlider->setEnabled(probe.sinkAvailable);
        volumeMuteBox->setEnabled(probe.sinkAvailable);
        micSlider->setEnabled(probe.sourceAvailable);
        micMuteBox->setEnabled(probe.sourceAvailable);

        // --- 时间 / NTP ---
        timeInfo = probe.timeInfo;
        timeReadable = probe.timeReadable;
        timeZoneCombo->clear();
        timeZoneCombo->addItems(probe.timeZones);
        // 回显当前时区；不在列表里就原样显示（Apply 时由 timedatectl 校验）
        const QString currentTimeZone = timeInfo.timeZone.isEmpty()
            ? QString::fromUtf8(QTimeZone::systemTimeZone().id())
            : timeInfo.timeZone;
        const int tzIndex = timeZoneCombo->findText(currentTimeZone);
        if (tzIndex >= 0)
            timeZoneCombo->setCurrentIndex(tzIndex);
        else
            timeZoneCombo->setEditText(currentTimeZone);
        timeZoneCombo->setEnabled(timeReadable);

        ntpCheckBox->setChecked(timeInfo.ntp);
        ntpCheckBox->setEnabled(timeReadable && timeInfo.canNtp);
        ntpServerEdit->setPlaceholderText(probe.defaultNtpServer);
        ntpServerEdit->setText(probe.ntpServer);
        ntpServerOnOpen = ntpServerEdit->text().trimmed();
        ntpServerEdit->setEnabled(timeReadable);
        ntpServerLabel->setVisible(timeInfo.ntp);
        ntpServerEdit->setVisible(timeInfo.ntp);
        // NTP 开启时手动设置时间无意义，禁用日期/时间两个控件
        const bool manualEditable = timeReadable && !timeInfo.ntp;
        dateEdit->setEnabled(manualEditable);
        timeEdit->setEnabled(manualEditable);

        // --- 硬件 / 版本 ---
        // 内存：容量（必要时附 DDR 类型）
        QString memText = formatBytes(probe.memBytes);
        if (!memText.isEmpty() && !probe.memType.isEmpty())
            memText += QStringLiteral(" (%1)").arg(probe.memType);
        // 硬盘：系统盘（根分区所在物理盘）整盘容量 + 总线类型，定位不到时回退到根分区容量
        quint64 diskBytes = probe.disk.bytes;
        if (diskBytes == 0) {
            const QStorageInfo rootStorage = QStorageInfo::root();
            if (rootStorage.isValid())
                diskBytes = quint64(rootStorage.bytesTotal());
        }
        QString diskText = formatBytes(diskBytes);
        if (!diskText.isEmpty() && !probe.disk.bus.isEmpty())
            diskText += QStringLiteral(" (%1)").arg(probe.disk.bus);
        cpuValueLabel->setText(probe.cpuModel.isEmpty() ? translate("unknown")
                                                        : probe.cpuModel);
        memValueLabel->setText(memText.isEmpty() ? translate("unknown") : memText);
        diskValueLabel->setText(diskText.isEmpty() ? translate("unknown") : diskText);
    };

    // 启动后台探测；弹窗立即显示，探测完成后回填
    auto *probeWatcher = new QFutureWatcher<SettingsProbe>(&dialog);
    QObject::connect(probeWatcher, &QFutureWatcher<SettingsProbe>::finished, &dialog,
                     [&, probeWatcher]() {
        applyProbe(probeWatcher->result());
        probeWatcher->deleteLater();
    });
    probeWatcher->setFuture(QtConcurrent::run(&collectSettingsProbe));

    // 预渲染首帧再进入模态事件循环：先 show + 同步 repaint，让窗口内容完整上屏后
    // 才 exec，避免模态弹出瞬间"内容慢半拍、背景先闪"的闪烁
    dialog.show();
    dialog.repaint();
    dialog.exec();
}

// 执行本机电源操作（关机 / 重启）：直接经 logind D-Bus 请求，不做二次确认。
// 权限由随包安装的 polkit 规则 /usr/share/polkit-1/rules.d/49-vdi-power.rules 放行，
// 因此普通用户（kiosk）无需密码即可执行。
void LoginWindow::doSystemPower(bool reboot)
{
    if (m_powerActionBusy)
        return;

    const QString title = translate(reboot ? "restart_system" : "shutdown");

    // 关机/重启前先停掉心跳与可能存在的 RDP 会话，避免进程残留
    m_powerActionBusy = true;
    if (m_powerButton)
        m_powerButton->setEnabled(false);
    stopHeartbeat();
    if (m_rdpProcess && m_rdpProcess->state() == QProcess::Running) {
        m_rdpProcess->terminate();
        if (!m_rdpProcess->waitForFinished(3000))
            m_rdpProcess->kill();
    }

    QDBusMessage dbusMessage = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.login1"),
        QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.login1.Manager"),
        reboot ? QStringLiteral("Reboot") : QStringLiteral("PowerOff"));
    dbusMessage << true; // interactive = true（标准语义），polkit 规则已直接放行

    const QDBusMessage reply =
        QDBusConnection::systemBus().call(dbusMessage, QDBus::Block, 3000);

    if (reply.type() == QDBusMessage::ErrorMessage) {
        qWarning() << "doSystemPower: logind call failed:"
                   << reply.errorName() << reply.errorMessage();
        m_powerActionBusy = false;
        if (m_powerButton)
            m_powerButton->setEnabled(true);
        QMessageBox::warning(this, title,
            translate("power_action_failed") + "\n" + reply.errorMessage());
        return;
    }

    // 调用成功：系统随即关机/重启，无需恢复界面状态
    qInfo() << "doSystemPower: logind accepted" << (reboot ? "Reboot" : "PowerOff");
}

// 处理返回按钮点击事件
void LoginWindow::onBackClicked()
{
    stopHeartbeat();

    m_stackedWidget->setCurrentIndex(0);
    m_token.clear();
    m_username.clear();
    m_server.clear();

    // 恢复登录按钮状态
    m_loginButton->setEnabled(true);
    m_loginButton->setText(translate("login"));

    // 清空并隐藏状态标签
    m_statusLabel->clear();
    m_statusLabel->hide();

    // 只有在"记住密码"未被勾选时才清空密码
    if (!m_rememberPasswordCheckBox->isChecked()) {
        m_passwordEdit->clear();
    }
}

// 处理刷新按钮点击事件
void LoginWindow::onRefreshClicked()
{
    fetchVmList();
}

// 处理修改密码按钮点击事件
void LoginWindow::onChangePasswordClicked()
{
    if (m_token.isEmpty() || m_username.isEmpty()) {
        QMessageBox::warning(this, translate("alert_title"), translate("please_login_first"));
        return;
    }

    // 创建密码输入对话框
    QDialog dialog(this);
    dialog.setWindowTitle(translate("change_password"));
    dialog.setFixedSize(400, 200);

    QVBoxLayout *layout = new QVBoxLayout(&dialog);

    QLabel *label1 = new QLabel(translate("enter_new_password"));
    QLineEdit *passwordEdit1 = new QLineEdit();
    passwordEdit1->setEchoMode(QLineEdit::Password);

    QLabel *label2 = new QLabel(translate("enter_new_password_again"));
    QLineEdit *passwordEdit2 = new QLineEdit();
    passwordEdit2->setEchoMode(QLineEdit::Password);

    QHBoxLayout *buttonLayout = new QHBoxLayout();
    QPushButton *okButton = new QPushButton(translate("confirm"));
    QPushButton *cancelButton = new QPushButton(translate("cancel"));

    buttonLayout->addStretch();
    buttonLayout->addWidget(okButton);
    buttonLayout->addWidget(cancelButton);

    layout->addWidget(label1);
    layout->addWidget(passwordEdit1);
    layout->addWidget(label2);
    layout->addWidget(passwordEdit2);
    layout->addLayout(buttonLayout);

    connect(okButton, &QPushButton::clicked, &dialog, &QDialog::accept);
    connect(cancelButton, &QPushButton::clicked, &dialog, &QDialog::reject);

    if (dialog.exec() == QDialog::Accepted) {
        QString password1 = passwordEdit1->text();
        QString password2 = passwordEdit2->text();

        if (password1.isEmpty()) {
            QMessageBox::warning(this, translate("alert_title"), translate("password_cannot_be_empty"));
            return;
        }

        if (password1 != password2) {
            QMessageBox::warning(this, translate("alert_title"), translate("passwords_do_not_match"));
            return;
        }

        // 发送修改密码请求
        QString urlStr = buildApiUrl("api/v1/users/password");

        QUrl url(urlStr);
        QNetworkRequest request(url);
        request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        request.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());

        QSslConfiguration sslConfig = request.sslConfiguration();
        sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
        request.setSslConfiguration(sslConfig);

        QJsonObject json;
        json["username"] = m_username;
        json["newPassword"] = password1;

        QJsonDocument doc(json);
        QByteArray data = doc.toJson();

        QNetworkReply *reply = m_networkManager->put(request, data);
        connect(reply, &QNetworkReply::finished, this, [this, reply]() {
            onChangePasswordReply(reply);
        });
    }
}

// 处理修改密码响应
void LoginWindow::onChangePasswordReply(QNetworkReply *reply)
{
    reply->deleteLater();

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        QMessageBox::warning(this, translate("change_password_failed"), translate("network_error_try_again"));
        return;
    }

    QByteArray responseData = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        QMessageBox::warning(this, translate("change_password_failed"), translate("server_response_error"));
        return;
    }

    QJsonObject json = doc.object();

    if (json.contains("code") && json["code"].toInt() == 0) {
        QMessageBox::information(this, translate("change_password_success"), translate("change_password_success"));
    } else {
        QString message = json.contains("message") ? json["message"].toString() : translate("change_password_failed");
        QMessageBox::warning(this, translate("change_password_failed"), message);
    }
}

// 获取虚拟机列表
void LoginWindow::fetchVmList()
{
    if (m_token.isEmpty()) {
        return;
    }

    QString urlStr = buildApiUrl("api/v1/users/" + m_username + "/vms");

    QUrl url(urlStr);
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());

    QSslConfiguration sslConfig = request.sslConfiguration();
    sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
    request.setSslConfiguration(sslConfig);

    m_vmListData.clear();

    QNetworkReply *reply = m_networkManager->get(request);
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        QByteArray data = reply->readAll();
        m_vmListData.append(data);
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onVmListReply(reply);
    });
}

// 处理虚拟机列表响应
void LoginWindow::onVmListReply(QNetworkReply *reply)
{
    reply->deleteLater();

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        m_vmStatusLabel->setText(translate("network_error"));
        m_vmStatusLabel->show();
        return;
    }

    QByteArray responseData = m_vmListData;
    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        m_vmStatusLabel->setText(translate("server_error"));
        m_vmStatusLabel->show();
        return;
    }

    QJsonObject json = doc.object();

    if (!json.contains("code") || json["code"].toInt() != 0) {
        m_vmStatusLabel->setText(translate("server_error"));
        m_vmStatusLabel->show();
        return;
    }

    QJsonArray vmArray = json["data"].toArray();

    updateVmListWidget();

    QVBoxLayout *vmListLayout = qobject_cast<QVBoxLayout*>(m_vmListWidget->layout());
    if (!vmListLayout) {
        return;
    }

    m_vmStatusLabels.clear();
    m_vmStartButtons.clear();

    for (const QJsonValue &vmValue : vmArray) {
        QJsonObject vmObj = vmValue.toObject();
        QString vmId = QString::number(vmObj.value("vmid").toInt());
        QString vmName = vmObj.value("vm_name").toString();

        QFrame *vmFrame = createVmItemWidget(vmName, vmId, "");
        vmListLayout->addWidget(vmFrame);

        fetchVmStatus(vmId);
    }
}

// 处理虚拟机启动按钮点击事件
void LoginWindow::onVmStartClicked(const QString &vmId)
{
    if (m_token.isEmpty()) {
        return;
    }

    QPushButton *startButton = m_vmStartButtons.value(vmId);
    if (startButton) {
        startButton->setEnabled(false);
    }

    QString urlStr = buildApiUrl("api/v1/vm/" + vmId + "/start");

    QUrl url(urlStr);
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());

    QSslConfiguration sslConfig = request.sslConfiguration();
    sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
    request.setSslConfiguration(sslConfig);

    m_vmStartData[vmId].clear();

    QNetworkReply *reply = m_networkManager->post(request, QByteArray());

    QTimer *timer = new QTimer(this);
    timer->setSingleShot(true);
    timer->setInterval(5000);
    connect(timer, &QTimer::timeout, this, [this, reply, vmId, timer]() {
        if (reply && reply->isRunning()) {
            reply->abort();
        }
        QPushButton *startButton = m_vmStartButtons.value(vmId);
        if (startButton) {
            startButton->setEnabled(true);
        }
        timer->deleteLater();
    });

    connect(reply, &QNetworkReply::readyRead, this, [this, reply, vmId]() {
        QByteArray data = reply->readAll();
        m_vmStartData[vmId].append(data);
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, vmId, timer]() {
        timer->stop();
        timer->deleteLater();
        onVmStartReply(reply, vmId);
    });

    timer->start();
}

// 处理虚拟机启动响应
void LoginWindow::onVmStartReply(QNetworkReply *reply, const QString &vmId)
{
    reply->deleteLater();

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        QPushButton *startButton = m_vmStartButtons.value(vmId);
        if (startButton) {
            startButton->setEnabled(true);
        }
        return;
    }

    QByteArray responseData = m_vmStartData[vmId];
    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        QPushButton *startButton = m_vmStartButtons.value(vmId);
        if (startButton) {
            startButton->setEnabled(true);
        }
        return;
    }

    QJsonObject json = doc.object();

    if (json.contains("code") && json["code"].toInt() == 0) {
        updateVmStatus(vmId, "running", true);
    } else {
        QPushButton *startButton = m_vmStartButtons.value(vmId);
        if (startButton) {
            startButton->setEnabled(true);
        }
    }
}

// 处理虚拟机关机按钮点击事件
void LoginWindow::onVmStopClicked(const QString &vmId)
{
    QString url = buildApiUrl(QString("/api/v1/vm/%1/shutdown").arg(vmId));

    QNetworkRequest request(url);
    request.setRawHeader(QByteArray("Authorization"), QByteArray("Bearer " + m_token.toUtf8()));
    request.setHeader(QNetworkRequest::ContentTypeHeader, QByteArray("application/json"));

    QNetworkReply *reply = m_networkManager->post(request, QByteArray());
    connect(reply, &QNetworkReply::finished, this, [this, reply, vmId]() {
        onVmStopReply(reply, vmId);
    });
}

// 处理虚拟机关机响应
void LoginWindow::onVmStopReply(QNetworkReply *reply, const QString &vmId)
{
    reply->deleteLater();

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        qWarning() << "onVmStopReply: error =" << reply->error() << reply->errorString();
        return;
    }

    QByteArray responseData = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        qWarning() << "onVmStopReply: invalid JSON response";
        return;
    }

    QJsonObject json = doc.object();
    qInfo() << "onVmStopReply: json =" << json;
    if (json.contains("code") && json["code"].toInt() == 0) {
        qInfo() << "onVmStopReply: stop success";
        updateVmStatus(vmId, "stopped", true);
    }
}

// 处理虚拟机重启按钮点击事件
void LoginWindow::onVmRestartClicked(const QString &vmId)
{
    QString url = buildApiUrl(QString("/api/v1/vm/%1/restart").arg(vmId));

    QNetworkRequest request(url);
    request.setRawHeader(QByteArray("Authorization"), QByteArray("Bearer " + m_token.toUtf8()));
    request.setHeader(QNetworkRequest::ContentTypeHeader, QByteArray("application/json"));

    QNetworkReply *reply = m_networkManager->post(request, QByteArray());
    connect(reply, &QNetworkReply::finished, this, [this, reply, vmId]() {
        onQVmRestartReply(reply, vmId);
    });
}

// 处理虚拟机重启响应
void LoginWindow::onQVmRestartReply(QNetworkReply *reply, const QString &vmId)
{
    reply->deleteLater();

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        qWarning() << "onQVmRestartReply: error =" << reply->error() << reply->errorString();
        return;
    }

    QByteArray responseData = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        qWarning() << "onQVmRestartReply: invalid JSON response";
        return;
    }

    QJsonObject json = doc.object();
    qInfo() << "onQVmRestartReply: json =" << json;
    if (json.contains("code") && json["code"].toInt() == 0) {
        qInfo() << "onQVmRestartReply: restart success";
        updateVmStatus(vmId, "running", true);
    } else {
        qWarning() << "onQVmRestartReply: restart failed";
    }
}

// 处理虚拟机恢复按钮点击事件
void LoginWindow::onVmRestoreClicked(const QString &vmId)
{
    QString url = buildApiUrl(QString("/api/v1/vm/%1/rollback").arg(vmId));

    QNetworkRequest request(url);
    request.setRawHeader(QByteArray("Authorization"), QByteArray("Bearer " + m_token.toUtf8()));
    request.setHeader(QNetworkRequest::ContentTypeHeader, QByteArray("application/json"));

    QNetworkReply *reply = m_networkManager->post(request, QByteArray());
    connect(reply, &QNetworkReply::finished, this, [this, reply, vmId]() {
        onVmRestoreReply(reply, vmId);
    });
}

// 处理虚拟机还原响应
void LoginWindow::onVmRestoreReply(QNetworkReply *reply, const QString &vmId)
{
    reply->deleteLater();

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        qWarning() << "onVmRestoreReply: error =" << reply->error() << reply->errorString();
        return;
    }

    QByteArray responseData = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        qWarning() << "onVmRestoreReply: invalid JSON response";
        return;
    }

    QJsonObject json = doc.object();
    qInfo() << "onVmRestoreReply: json =" << json;
    if (json.contains("code") && json["code"].toInt() == 0) {
        qInfo() << "onVmRestoreReply: restore success";
        updateVmStatus(vmId, "stopped", true);
    }
}

// 处理虚拟机连接按钮点击事件
void LoginWindow::onVmConnectClicked(const QString &vmId)
{
    qInfo() << "onVmConnectClicked: vmId =" << vmId;
    QString url = buildApiUrl(QString("/api/v1/vm/%1/rdp").arg(vmId));
    qInfo() << "onVmConnectClicked: url =" << url;

    QNetworkRequest request(url);
    request.setRawHeader(QByteArray("Authorization"), QByteArray("Bearer " + m_token.toUtf8()));

    QNetworkReply *reply = m_networkManager->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, vmId]() {
        onVmRdpFileReply(reply, vmId);
    });
}

// 处理RDP文件下载响应
void LoginWindow::onVmRdpFileReply(QNetworkReply *reply, const QString &vmId)
{
    reply->deleteLater();

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        qWarning() << "onVmRdpFileReply: error =" << reply->error() << reply->errorString();
        QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
        return;
    }

    QByteArray rdpData = reply->readAll();
    qInfo() << "onVmRdpFileReply: rdpData.size() =" << rdpData.size();

    // 保存RDP文件到用户应用数据目录
    QString appLocalAppData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);

    QDir appDataDir(appLocalAppData);
    if (!appDataDir.exists()) {
        appDataDir.mkpath(".");
    }

    QString rdpFilePath = appDataDir.filePath("template.rdp");

    QFile rdpFile(rdpFilePath);
    if (!rdpFile.open(QIODevice::WriteOnly)) {
        qWarning() << "onVmRdpFileReply: failed to open file for writing";
        QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
        return;
    }

    qint64 bytesWritten = rdpFile.write(rdpData);
    if (bytesWritten != rdpData.size()) {
        qWarning() << "onVmRdpFileReply: failed to write all data, written =" << bytesWritten << "expected =" << rdpData.size();
        QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
        return;
    }

    if (!rdpFile.flush()) {
        qWarning() << "onVmRdpFileReply: failed to flush file";
        QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
        return;
    }

    rdpFile.close();

    if (!QFile::exists(rdpFilePath)) {
        qWarning() << "onVmRdpFileReply: file does not exist after writing";
        QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
        return;
    }

    QFileInfo fileInfo(rdpFilePath);
    if (fileInfo.size() != rdpData.size()) {
        qWarning() << "onVmRdpFileReply: file size mismatch, actual =" << fileInfo.size() << "expected =" << rdpData.size();
        QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
        return;
    }

    qInfo() << "onVmRdpFileReply: file saved successfully";

    // 获取连接命令
    QString url = buildApiUrl(QString("/api/v1/vm/%1/login").arg(vmId));
    qInfo() << "onVmRdpFileReply: login url =" << url;

    QNetworkRequest request(url);
    request.setRawHeader(QByteArray("Authorization"), QByteArray("Bearer " + m_token.toUtf8()));
    request.setRawHeader(QByteArray("Content-Type"), QByteArray("application/json"));

    QNetworkReply *loginReply = m_networkManager->get(request);
    connect(loginReply, &QNetworkReply::finished, this, [this, loginReply, vmId]() {
        onVmLoginReply(loginReply, vmId);
    });
}

// 处理获取连接命令响应
void LoginWindow::onVmLoginReply(QNetworkReply *reply, const QString &vmId)
{
    reply->deleteLater();

    qInfo() << "onVmLoginReply: vmId =" << vmId;

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        qWarning() << "onVmLoginReply: error =" << reply->error() << reply->errorString();
        QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
        return;
    }

    QByteArray responseData = reply->readAll();

    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        qWarning() << "onVmLoginReply: invalid JSON response";
        QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
        return;
    }

    QJsonObject json = doc.object();
    qInfo() << "onVmLoginReply: json =" << json;

    if (json.contains("code") && json["code"].toInt() == 0) {
        QJsonObject data = json["data"].toObject();
        QString command = data.value("command").toString();

        if (command.isEmpty()) {
            qWarning() << "onVmLoginReply: command is empty";
            QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
            return;
        }

        qInfo() << "onVmLoginReply: command =" << command;

        // 执行连接命令
        QString appDir = QCoreApplication::applicationDirPath();

        QDir dir(appDir);
        QString binDir;

        // 尝试在应用程序目录下查找bin目录
        if (dir.exists("bin")) {
            binDir = dir.absoluteFilePath("bin");
        } else {
            // 向上查找bin目录
            while (dir.cdUp()) {
                if (dir.exists("bin")) {
                    binDir = dir.absoluteFilePath("bin");
                    break;
                }
            }
        }

        // 如果还是找不到，就使用应用程序目录/bin
        if (binDir.isEmpty()) {
            binDir = appDir + "/bin";
        }

        // 使用用户应用数据目录中的RDP文件
        QString appLocalAppData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        QString rdpFilePath = QDir(appLocalAppData).filePath("template.rdp");

        QStringList args = command.split(" ", Qt::SkipEmptyParts);
        if (args.isEmpty()) {
            qWarning() << "onVmLoginReply: command split is empty";
            QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
            return;
        }

        // 移除第一个参数（原始程序名，如 wfreerdp.exe 或 qf-client），
        // 替换为实际的 qf-client 路径
        args.removeFirst();
        QString programPath = binDir + "/qf-client";

        // 替换RDP文件路径为用户目录中的完整路径
        // 并展开环境变量（如 $HOME、$USER）
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (int i = 0; i < args.size(); ++i) {
            if (args[i].contains("template.rdp")) {
                args[i] = rdpFilePath;
            }
            // 展开 ~ 为用户 home 目录
            if (args[i].startsWith("~")) {
                args[i] = QDir::homePath() + args[i].mid(1);
            }
            // 展开 $VAR 和 ${VAR} 环境变量
            static QRegularExpression varRe("\\$\\{?([A-Za-z_][A-Za-z0-9_]*)\\}?");
            QRegularExpressionMatch match;
            int pos = 0;
            while ((match = varRe.match(args[i], pos)).hasMatch()) {
                QString varName = match.captured(1);
                QString varValue = env.value(varName);
                if (!varValue.isEmpty()) {
                    args[i].replace(match.capturedStart(), match.capturedLength(), varValue);
                    pos = match.capturedStart() + varValue.length();
                } else {
                    pos = match.capturedEnd();
                }
            }
        }

        if (m_rdpProcess) {
            if (m_rdpProcess->state() == QProcess::Running) {
                m_rdpProcess->terminate();
                if (!m_rdpProcess->waitForFinished(3000)) {
                    m_rdpProcess->kill();
                }
            }
            delete m_rdpProcess;
            m_rdpProcess = nullptr;
        }

        // 使用 /f（全屏）模式启动 qf-client，让 FreeRDP 自身处理分辨率
        // 避免 Qt DPR 检测问题导致分辨率参数错误
        args.append("/f");
        qInfo() << "onVmLoginReply: using /f fullscreen mode";

        m_rdpProcess = new QProcess(this);
        m_rdpProcess->setWorkingDirectory(binDir);

        connect(m_rdpProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this, &LoginWindow::onRdpProcessFinished);
        connect(m_rdpProcess, &QProcess::errorOccurred,
                this, &LoginWindow::onRdpProcessErrorOccurred);

        m_rdpProcess->start(programPath, args);

        qInfo() << "onVmLoginReply: starting qf-client process";
        qInfo() << "onVmLoginReply: programPath =" << programPath;
        qInfo() << "onVmLoginReply: arguments =" << args;
        qInfo() << "onVmLoginReply: workingDirectory =" << binDir;

        if (!m_rdpProcess->waitForStarted()) {
            qWarning() << "onVmLoginReply: failed to start process";
            qWarning() << "onVmLoginReply: error =" << m_rdpProcess->error();
            qWarning() << "onVmLoginReply: errorString =" << m_rdpProcess->errorString();
            QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
        }
    } else {
        qWarning() << "onVmLoginReply: code =" << json["code"].toInt();
        QMessageBox::warning(this, translate("connect"), translate("connect_failed"));
    }
}

void LoginWindow::onRdpProcessFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    qInfo() << "onRdpProcessFinished: exitCode =" << exitCode;
    qInfo() << "onRdpProcessFinished: exitStatus =" << exitStatus;

    if (m_rdpProcess) {
        qInfo() << "onRdpProcessFinished: stdout =" << m_rdpProcess->readAllStandardOutput();
        qInfo() << "onRdpProcessFinished: stderr =" << m_rdpProcess->readAllStandardError();
    }
}

void LoginWindow::onRdpProcessErrorOccurred(QProcess::ProcessError error)
{
    qWarning() << "onRdpProcessErrorOccurred: error =" << error;
    if (m_rdpProcess) {
        qWarning() << "onRdpProcessErrorOccurred: errorString =" << m_rdpProcess->errorString();
    }
}

void LoginWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
}

// 获取虚拟机状态
void LoginWindow::fetchVmStatus(const QString &vmId)
{
    if (m_token.isEmpty()) {
        return;
    }

    QString urlStr = buildApiUrl("api/v1/vm/" + vmId + "/currentstatus");

    QUrl url(urlStr);
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());

    QSslConfiguration sslConfig = request.sslConfiguration();
    sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
    request.setSslConfiguration(sslConfig);

    m_vmStatusData[vmId].clear();

    QNetworkReply *reply = m_networkManager->get(request);
    connect(reply, &QNetworkReply::readyRead, this, [this, reply, vmId]() {
        QByteArray data = reply->readAll();
        m_vmStatusData[vmId].append(data);
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, vmId]() {
        onVmStatusReply(reply, vmId);
    });
}

// 处理虚拟机状态响应
void LoginWindow::onVmStatusReply(QNetworkReply *reply, const QString &vmId)
{
    reply->deleteLater();

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        return;
    }

    QByteArray responseData = m_vmStatusData[vmId];
    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        return;
    }

    QJsonObject json = doc.object();

    if (!json.contains("code") || json["code"].toInt() != 0) {
        return;
    }

    QJsonObject data = json["data"].toObject();
    QString status = data.value("status").toString();

    updateVmStatus(vmId, status);
}

// 更新虚拟机状态显示
void LoginWindow::updateVmStatus(const QString &vmId, const QString &status, bool delaySnapshot)
{
    QLabel *statusLabel = m_vmStatusLabels.value(vmId);
    if (!statusLabel) {
        return;
    }

    QString statusText;
    QString statusColor = "#64748b";

    if (status == "running") {
        statusText = translate("status_running");
        statusColor = "#10b981";
    } else if (status == "stopped") {
        statusText = translate("status_stopped");
        statusColor = "#ef4444";
    } else if (status == "paused") {
        statusText = translate("status_paused");
        statusColor = "#f59e0b";
    } else {
        statusText = translate("status_unknown");
        statusColor = "#dc3545";
    }

    statusLabel->setText(statusText);
    statusLabel->setStyleSheet(
        "font-size: 13px;"
        "color: " + statusColor + ";"
        "padding: 5px 10px;"
        "background-color: white;"
        "border-radius: 6px;"
        "border: 1px solid " + statusColor + ";"
    );

    if (delaySnapshot) {
        // 操作后延迟 2 分钟再查快照，给服务器端处理时间
        QTimer::singleShot(120000, this, [this, vmId]() {
            fetchVmSnapshot(vmId);
        });
    } else {
        fetchVmSnapshot(vmId);
    }
}

// 查询虚拟机快照
void LoginWindow::fetchVmSnapshot(const QString &vmId)
{
    if (m_token.isEmpty()) {
        return;
    }

    QString urlStr = buildApiUrl("api/v1/vm/" + vmId + "/hasmilestone");

    QUrl url(urlStr);
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());

    QSslConfiguration sslConfig = request.sslConfiguration();
    sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
    request.setSslConfiguration(sslConfig);

    QNetworkReply *reply = m_networkManager->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, vmId]() {
        onVmSnapshotReply(reply, vmId);
    });
}

// 处理虚拟机快照响应
void LoginWindow::onVmSnapshotReply(QNetworkReply *reply, const QString &vmId)
{
    reply->deleteLater();

    if (isTokenExpired(reply)) {
        handleTokenExpired();
        return;
    }

    QPushButton *restoreButton = m_vmRestoreButtons.value(vmId);
    if (!restoreButton) {
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        qInfo() << "onVmSnapshotReply: error =" << reply->error() << reply->errorString();
        restoreButton->setVisible(false);
        m_vmHasSnapshot[vmId] = false;
        return;
    }

    QByteArray responseData = reply->readAll();

    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        qWarning() << "onVmSnapshotReply: invalid JSON response";
        restoreButton->setVisible(false);
        m_vmHasSnapshot[vmId] = false;
        return;
    }

    QJsonObject json = doc.object();
    qInfo() << "onVmSnapshotReply: json =" << json;

    if (json.contains("code") && json["code"].toInt() == 0) {
        restoreButton->setVisible(true);
        m_vmHasSnapshot[vmId] = true;
    } else {
        restoreButton->setVisible(false);
        m_vmHasSnapshot[vmId] = false;
    }
}

// 初始化多语言翻译字典
void LoginWindow::initTranslations()
{
    m_translations["en_US"]["title"] = "VDI Login";
    m_translations["en_US"]["server"] = "Server";
    m_translations["en_US"]["username"] = "Username";
    m_translations["en_US"]["password"] = "Password";
    m_translations["en_US"]["remember_password"] = "Remember Password";
    m_translations["en_US"]["auto_login"] = "Auto Login";
    m_translations["en_US"]["login"] = "Login";
    m_translations["en_US"]["logging_in"] = "Logging in...";
    m_translations["en_US"]["network_error"] = "Network error, please check server address";
    m_translations["en_US"]["alert_title"] = "Alert";
    m_translations["en_US"]["enter_server_address"] = "Please enter server address";
    m_translations["en_US"]["enter_username"] = "Please enter username";
    m_translations["en_US"]["enter_password"] = "Please enter password";
    m_translations["en_US"]["success"] = "Success";
    m_translations["en_US"]["login_success"] = "Login successful!";
    m_translations["en_US"]["login_failed"] = "Login failed";
    m_translations["en_US"]["server_unreachable"] = "Server unreachable";
    m_translations["en_US"]["invalid_server_format"] = "Invalid server address format. Please enter domain or IP (e.g., vdi.example.com or 192.168.1.60)";
    m_translations["en_US"]["invalid_username_password"] = "Invalid username or password";
    m_translations["en_US"]["account_locked"] = "Account locked, please try again after 30 minutes";
    m_translations["en_US"]["token_expired"] = "Token expired, please login again";
    m_translations["en_US"]["vm_list_title"] = "Virtual Machine List";
    m_translations["en_US"]["back"] = "Back";
    m_translations["en_US"]["refresh"] = "Refresh";
    m_translations["en_US"]["server_error"] = "Server error";
    m_translations["en_US"]["start"] = "Start";
    m_translations["en_US"]["stop"] = "Shutdown";
    m_translations["en_US"]["restart"] = "Restart";
    m_translations["en_US"]["restore"] = "Restore";
    m_translations["en_US"]["connect"] = "Connect";
    m_translations["en_US"]["start_vm"] = "Start virtual machine";
    m_translations["en_US"]["stop_vm"] = "Stop virtual machine";
    m_translations["en_US"]["restart_vm"] = "Restart virtual machine";
    m_translations["en_US"]["restore_vm"] = "Restore virtual machine";
    m_translations["en_US"]["connect_vm"] = "Connect";
    m_translations["en_US"]["connect_failed"] = "Connection failed";
    m_translations["en_US"]["connect_success"] = "Connection successful";
    m_translations["en_US"]["disconnect"] = "Disconnect";
    m_translations["en_US"]["status_running"] = "Running";
    m_translations["en_US"]["status_stopped"] = "Stopped";
    m_translations["en_US"]["status_paused"] = "Paused";
    m_translations["en_US"]["status_unknown"] = "Unknown";
    m_translations["en_US"]["change_password"] = "Change Password";
    m_translations["en_US"]["enter_new_password"] = "Please enter new password:";
    m_translations["en_US"]["enter_new_password_again"] = "Please enter new password again:";
    m_translations["en_US"]["confirm"] = "Confirm";
    m_translations["en_US"]["cancel"] = "Cancel";
    m_translations["en_US"]["password_cannot_be_empty"] = "Password cannot be empty";
    m_translations["en_US"]["passwords_do_not_match"] = "Passwords do not match";
    m_translations["en_US"]["change_password_success"] = "Password changed successfully";
    m_translations["en_US"]["change_password_failed"] = "Failed to change password";
    m_translations["en_US"]["please_login_first"] = "Please login first";
    m_translations["en_US"]["network_error_try_again"] = "Network error, please try again later";
    m_translations["en_US"]["server_response_error"] = "Server response format error";
    m_translations["en_US"]["settings"] = "Settings";
    m_translations["en_US"]["general_settings"] = "General";
    m_translations["en_US"]["language"] = "Language";
    m_translations["en_US"]["network_settings"] = "Network Settings";
    m_translations["en_US"]["enable_ssh"] = "Enable SSH";
    m_translations["en_US"]["apply_ssh_failed"] = "Failed to change SSH service";
    m_translations["en_US"]["ssh_service"] = "SSH Service";
    m_translations["en_US"]["ping_test"] = "Ping Test";
    m_translations["en_US"]["test"] = "Test";
    m_translations["en_US"]["dhcp"] = "DHCP";
    m_translations["en_US"]["static_ip"] = "Static IP";
    m_translations["en_US"]["ip_address"] = "IP Address";
    m_translations["en_US"]["subnet_mask"] = "Subnet Mask";
    m_translations["en_US"]["gateway"] = "Gateway";
    m_translations["en_US"]["dns_server"] = "DNS Server";
    m_translations["en_US"]["network_interface"] = "\x49\x6E\x74\x65\x72\x66\x61\x63\x65";
    m_translations["en_US"]["no_ethernet_device"] = "\x4E\x6F\x20\x77\x69\x72\x65\x64\x20\x6E\x65\x74\x77\x6F\x72\x6B\x20\x63\x61\x72\x64\x20\x64\x65\x74\x65\x63\x74\x65\x64";
    m_translations["en_US"]["invalid_ip"] = "\x49\x6E\x76\x61\x6C\x69\x64\x20\x49\x50\x20\x61\x64\x64\x72\x65\x73\x73";
    m_translations["en_US"]["invalid_gateway"] = "\x49\x6E\x76\x61\x6C\x69\x64\x20\x67\x61\x74\x65\x77\x61\x79\x20\x61\x64\x64\x72\x65\x73\x73";
    m_translations["en_US"]["invalid_dns"] = "\x49\x6E\x76\x61\x6C\x69\x64\x20\x44\x4E\x53\x20\x61\x64\x64\x72\x65\x73\x73";
    m_translations["en_US"]["gateway_not_in_subnet"] = "\x47\x61\x74\x65\x77\x61\x79\x20\x69\x73\x20\x6E\x6F\x74\x20\x69\x6E\x20\x74\x68\x65\x20\x73\x61\x6D\x65\x20\x73\x75\x62\x6E\x65\x74\x20\x61\x73\x20\x74\x68\x65\x20\x49\x50\x20\x61\x64\x64\x72\x65\x73\x73";
    m_translations["en_US"]["apply_network_failed"] = "\x46\x61\x69\x6C\x65\x64\x20\x74\x6F\x20\x61\x70\x70\x6C\x79\x20\x6E\x65\x74\x77\x6F\x72\x6B\x20\x73\x65\x74\x74\x69\x6E\x67\x73";
    m_translations["en_US"]["ping_enter_host"] = "Please enter a host to ping";
    m_translations["en_US"]["ping_success"] = "Ping succeeded";
    m_translations["en_US"]["ping_failed"] = "Ping failed";
    m_translations["en_US"]["testing"] = "Testing...";
    m_translations["en_US"]["packet_size"] = "Packet Size";
    m_translations["en_US"]["continuous_ping"] = "Continuous Ping";
    m_translations["en_US"]["stop_ping"] = "Stop";
    m_translations["en_US"]["close"] = "Close";
    m_translations["en_US"]["invalid_packet_size"] = "Invalid packet size";
    m_translations["en_US"]["display_settings"] = "Display Settings";
    m_translations["en_US"]["apply_display_failed"] = "Failed to change display settings";
    m_translations["en_US"]["apply_brightness_failed"] = "Failed to change brightness";
    m_translations["en_US"]["screen_resolution"] = "Screen Resolution";
    m_translations["en_US"]["screen_rotation"] = "Screen Rotation";
    m_translations["en_US"]["brightness"] = "Brightness";
    m_translations["en_US"]["audio_settings"] = "Audio";
    m_translations["en_US"]["volume"] = "Volume";
    m_translations["en_US"]["microphone"] = "Microphone";
    m_translations["en_US"]["mute"] = "Mute";
    m_translations["en_US"]["apply_audio_failed"] = "Failed to change audio settings";
    m_translations["en_US"]["resolution_follow_display"] = "Follow Display";
    m_translations["en_US"]["date_time_settings"] = "Date & Time";
    m_translations["en_US"]["time_zone"] = "Time Zone";
    m_translations["en_US"]["date"] = "Date";
    m_translations["en_US"]["time"] = "Time";
    m_translations["en_US"]["enable_ntp"] = "Enable NTP";
    m_translations["en_US"]["invalid_ntp_server"] = "Invalid NTP server address";
    m_translations["en_US"]["apply_datetime_failed"] = "Failed to change date and time settings";
    m_translations["en_US"]["ntp_server"] = "NTP Server";
    m_translations["en_US"]["cpu"] = "CPU";
    m_translations["en_US"]["memory"] = "Memory";
    m_translations["en_US"]["disk"] = "Disk";
    m_translations["en_US"]["client_version"] = "Version";
    m_translations["en_US"]["unknown"] = "Unknown";
    m_translations["en_US"]["system_operations"] = "System Operations";
    m_translations["en_US"]["shutdown"] = "Shutdown";
    m_translations["en_US"]["restart_system"] = "Restart";
    m_translations["en_US"]["apply"] = "Apply";
    m_translations["en_US"]["power_action_failed"] = "Failed to perform the power operation.";

    m_translations["zh_CN"]["title"] = "VDI \xE7\x99\xBB\xE5\xBD\x95";
    m_translations["zh_CN"]["server"] = "\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8";
    m_translations["zh_CN"]["username"] = "\xE7\x94\xA8\xE6\x88\xB7\xE5\x90\x8D";
    m_translations["zh_CN"]["password"] = "\xE5\xAF\x86\xE7\xA0\x81";
    m_translations["zh_CN"]["remember_password"] = "\xE8\xAE\xB0\xE4\xBD\x8F\xE5\xAF\x86\xE7\xA0\x81";
    m_translations["zh_CN"]["auto_login"] = "\xE8\x87\xAA\xE5\x8A\xA8\xE7\x99\xBB\xE5\xBD\x95";
    m_translations["zh_CN"]["login"] = "\xE7\x99\xBB\xE5\xBD\x95";
    m_translations["zh_CN"]["logging_in"] = "\xE7\x99\xBB\xE5\xBD\x95\xE4\xB8\xAD...";
    m_translations["zh_CN"]["network_error"] = "\xE7\xBD\x91\xE7\xBB\x9C\xE9\x94\x99\xE8\xAF\xAF\xEF\xBC\x8C\xE8\xAF\xB7\xE6\xA3\x80\xE6\x9F\xA5\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8\xE5\x9C\xB0\xE5\x9D\x80";
    m_translations["zh_CN"]["alert_title"] = "\xE6\x8F\x90\xE7\xA4\xBA";
    m_translations["zh_CN"]["enter_server_address"] = "\xE8\xAF\xB7\xE8\xBE\x93\xE5\x85\xA5\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8\xE5\x9C\xB0\xE5\x9D\x80";
    m_translations["zh_CN"]["enter_username"] = "\xE8\xAF\xB7\xE8\xBE\x93\xE5\x85\xA5\xE7\x94\xA8\xE6\x88\xB7\xE5\x90\x8D";
    m_translations["zh_CN"]["enter_password"] = "\xE8\xAF\xB7\xE8\xBE\x93\xE5\x85\xA5\xE5\xAF\x86\xE7\xA0\x81";
    m_translations["zh_CN"]["success"] = "\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["zh_CN"]["login_success"] = "\xE7\x99\xBB\xE5\xBD\x95\xE6\x88\x90\xE5\x8A\x9F\xEF\xBC\x81";
    m_translations["zh_CN"]["login_failed"] = "\xE7\x99\xBB\xE5\xBD\x95\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["server_unreachable"] = "\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8\xE4\xB8\x8D\xE5\x8F\xAF\xE8\xBE\xBE";
    m_translations["zh_CN"]["invalid_server_format"] = "\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8\xE5\x9C\xB0\xE5\x9D\x80\xE6\xA0\xBC\xE5\xBC\x8F\xE9\x94\x99\xE8\xAF\xAF\xE3\x80\x82\xE8\xAF\xB7\xE8\xBE\x93\xE5\x85\xA5\xE5\x9F\x9F\xE5\x90\x8D\xE6\x88\x96IP\xE5\x9C\xB0\xE5\x9D\x80\xEF\xBC\x88\xE5\xA6\x82\xEF\xBC\x9Avdi.example.com \xE6\x88\x96 192.168.1.60\xEF\xBC\x89";
    m_translations["zh_CN"]["invalid_username_password"] = "\xE8\xBE\x93\xE5\x85\xA5\xE7\x9A\x84\xE7\x94\xA8\xE6\x88\xB7\xE5\x90\x8D\xE6\x88\x96\xE5\xAF\x86\xE7\xA0\x81\xE6\x9C\x89\xE8\xAF\xAF\xEF\xBC\x8C\xE8\xAF\xB7\xE9\x87\x8D\xE6\x96\xB0\xE8\xBE\x93\xE5\x85\xA5";
    m_translations["zh_CN"]["account_locked"] = "\xE8\xB4\xA6\xE6\x88\xB7\xE5\xB7\xB2\xE9\x94\x81\xE5\xAE\x9A\xEF\xBC\x8C\xE8\xAF\xB7 30 \xE5\x88\x86\xE9\x92\x9F\xE5\x90\x8E\xE5\x86\x8D\xE8\xAF\x95";
    m_translations["zh_CN"]["token_expired"] = "Token\xE5\xB7\xB2\xE8\xBF\x87\xE6\x9C\x9F\xEF\xBC\x8C\xE8\xAF\xB7\xE9\x87\x8D\xE6\x96\xB0\xE7\x99\xBB\xE5\xBD\x95";
    m_translations["zh_CN"]["vm_list_title"] = "\xE8\x99\x9A\xE6\x8B\x9F\xE6\x9C\xBA\xE5\x88\x97\xE8\xA1\xA8";
    m_translations["zh_CN"]["back"] = "\xE8\xBF\x94\xE5\x9B\x9E";
    m_translations["zh_CN"]["refresh"] = "\xE5\x88\xB7\xE6\x96\xB0";
    m_translations["zh_CN"]["server_error"] = "\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8\xE9\x94\x99\xE8\xAF\xAF";
    m_translations["zh_CN"]["start"] = "\xE5\xBC\x80\xE6\x9C\xBA";
    m_translations["zh_CN"]["stop"] = "\xE5\x85\xB3\xE6\x9C\xBA";
    m_translations["zh_CN"]["restart"] = "\xE9\x87\x8D\xE5\x90\xAF";
    m_translations["zh_CN"]["restore"] = "\xE8\xBF\x98\xE5\x8E\x9F";
    m_translations["zh_CN"]["start_vm"] = "\xE5\xBC\x80\xE6\x9C\xBA";
    m_translations["zh_CN"]["stop_vm"] = "\xE5\x85\xB3\xE6\x9C\xBA";
    m_translations["zh_CN"]["restart_vm"] = "\xE9\x87\x8D\xE5\x90\xAF";
    m_translations["zh_CN"]["restore_vm"] = "\xE8\xBF\x98\xE5\x8E\x9F";
    m_translations["zh_CN"]["connect"] = "\xE8\xBF\x9E\xE6\x8E\xA5";
    m_translations["zh_CN"]["connect_vm"] = "\xE8\xBF\x9E\xE6\x8E\xA5";
    m_translations["zh_CN"]["connect_failed"] = "\xE8\xBF\x9E\xE6\x8E\xA5\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["connect_success"] = "\xE8\xBF\x9E\xE6\x8E\xA5\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["zh_CN"]["disconnect"] = "\xE7\xBB\x93\xE6\x9D\x9F\xE8\xBF\x9E\xE6\x8E\xA5";
    m_translations["zh_CN"]["status_running"] = "\xE8\xBF\x90\xE8\xA1\x8C\xE4\xB8\xAD";
    m_translations["zh_CN"]["status_stopped"] = "\xE5\xB7\xB2\xE5\x85\xB3\xE6\x9C\xBA";
    m_translations["zh_CN"]["status_paused"] = "\xE5\xB7\xB2\xE6\x9A\x82\xE5\x81\x9C";
    m_translations["zh_CN"]["status_unknown"] = "\xE6\x9C\xAA\xE7\x9F\xA5";
    m_translations["zh_CN"]["change_password"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE5\xAF\x86\xE7\xA0\x81";
    m_translations["zh_CN"]["enter_new_password"] = "\xE8\xAF\xB7\xE8\xBE\x93\xE5\x85\xA5\xE6\x96\xB0\xE5\xAF\x86\xE7\xA0\x81:";
    m_translations["zh_CN"]["enter_new_password_again"] = "\xE8\xAF\xB7\xE5\x86\x8D\xE6\xAC\xA1\xE8\xBE\x93\xE5\x85\xA5\xE6\x96\xB0\xE5\xAF\x86\xE7\xA0\x81:";
    m_translations["zh_CN"]["confirm"] = "\xE7\xA1\xAE\xE5\xAE\x9A";
    m_translations["zh_CN"]["cancel"] = "\xE5\x8F\x96\xE6\xB6\x88";
    m_translations["zh_CN"]["password_cannot_be_empty"] = "\xE5\xAF\x86\xE7\xA0\x81\xE4\xB8\x8D\xE8\x83\xBD\xE4\xB8\xBA\xE7\xA9\xBA";
    m_translations["zh_CN"]["passwords_do_not_match"] = "\xE4\xB8\xA4\xE6\xAC\xA1\xE8\xBE\x93\xE5\x85\xA5\xE7\x9A\x84\xE5\xAF\x86\xE7\xA0\x81\xE4\xB8\x8D\xE4\xB8\x80\xE8\x87\xB4";
    m_translations["zh_CN"]["change_password_success"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE5\xAF\x86\xE7\xA0\x81\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["zh_CN"]["change_password_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE5\xAF\x86\xE7\xA0\x81\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["please_login_first"] = "\xE8\xAF\xB7\xE5\x85\x88\xE7\x99\xBB\xE5\xBD\x95";
    m_translations["zh_CN"]["network_error_try_again"] = "\xE7\xBD\x91\xE7\xBB\x9C\xE9\x94\x99\xE8\xAF\xAF\xEF\xBC\x8C\xE8\xAF\xB7\xE7\xA8\x8D\xE5\x90\x8E\xE9\x87\x8D\xE8\xAF\x95";
    m_translations["zh_CN"]["server_response_error"] = "\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8\xE5\x93\x8D\xE5\xBA\x94\xE6\xA0\xBC\xE5\xBC\x8F\xE9\x94\x99\xE8\xAF\xAF";
    m_translations["zh_CN"]["settings"] = "\xE8\xAE\xBE\xE7\xBD\xAE";
    m_translations["zh_CN"]["general_settings"] = "\xE9\x80\x9A\xE7\x94\xA8";
    m_translations["zh_CN"]["language"] = "\xE8\xAF\xAD\xE8\xA8\x80";
    m_translations["zh_CN"]["network_settings"] = "\xE7\xBD\x91\xE7\xBB\x9C\xE8\xAE\xBE\xE7\xBD\xAE";
    m_translations["zh_CN"]["enable_ssh"] = "\xE5\x90\xAF\xE7\x94\xA8 SSH";
    m_translations["zh_CN"]["ssh_service"] = "\x53\x53\x48\x20\xE6\x9C\x8D\xE5\x8A\xA1";
    m_translations["zh_CN"]["apply_ssh_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9 SSH \xE6\x9C\x8D\xE5\x8A\xA1\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["ping_test"] = "\x50\x69\x6E\x67\x20\xE6\xA3\x80\xE6\xB5\x8B";
    m_translations["zh_CN"]["test"] = "\xE6\xB5\x8B\xE8\xAF\x95";
    m_translations["zh_CN"]["dhcp"] = "\x44\x48\x43\x50";
    m_translations["zh_CN"]["static_ip"] = "\xE9\x9D\x99\xE6\x80\x81\x20\x49\x50";
    m_translations["zh_CN"]["ip_address"] = "\x49\x50\x20\xE5\x9C\xB0\xE5\x9D\x80";
    m_translations["zh_CN"]["subnet_mask"] = "\xE5\xAD\x90\xE7\xBD\x91\xE6\x8E\xA9\xE7\xA0\x81";
    m_translations["zh_CN"]["gateway"] = "\xE7\xBD\x91\xE5\x85\xB3";
    m_translations["zh_CN"]["dns_server"] = "\x44\x4E\x53\x20\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8";
    m_translations["zh_CN"]["network_interface"] = "\xE7\xBD\x91\xE5\x8D\xA1";
    m_translations["zh_CN"]["no_ethernet_device"] = "\xE6\x9C\xAA\xE6\xA3\x80\xE6\xB5\x8B\xE5\x88\xB0\xE6\x9C\x89\xE7\xBA\xBF\xE7\xBD\x91\xE5\x8D\xA1";
    m_translations["zh_CN"]["invalid_ip"] = "\x49\x50\x20\xE5\x9C\xB0\xE5\x9D\x80\xE6\xA0\xBC\xE5\xBC\x8F\xE4\xB8\x8D\xE6\xAD\xA3\xE7\xA1\xAE";
    m_translations["zh_CN"]["invalid_gateway"] = "\xE7\xBD\x91\xE5\x85\xB3\xE5\x9C\xB0\xE5\x9D\x80\xE6\xA0\xBC\xE5\xBC\x8F\xE4\xB8\x8D\xE6\xAD\xA3\xE7\xA1\xAE";
    m_translations["zh_CN"]["invalid_dns"] = "\x44\x4E\x53\x20\xE5\x9C\xB0\xE5\x9D\x80\xE6\xA0\xBC\xE5\xBC\x8F\xE4\xB8\x8D\xE6\xAD\xA3\xE7\xA1\xAE";
    m_translations["zh_CN"]["gateway_not_in_subnet"] = "\xE7\xBD\x91\xE5\x85\xB3\xE4\xB8\x8E\x20\x49\x50\x20\xE5\x9C\xB0\xE5\x9D\x80\xE4\xB8\x8D\xE5\x9C\xA8\xE5\x90\x8C\xE4\xB8\x80\xE7\xBD\x91\xE6\xAE\xB5";
    m_translations["zh_CN"]["apply_network_failed"] = "\xE7\xBD\x91\xE7\xBB\x9C\xE9\x85\x8D\xE7\xBD\xAE\xE5\xBA\x94\xE7\x94\xA8\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["ping_enter_host"] = "\xE8\xAF\xB7\xE8\xBE\x93\xE5\x85\xA5\xE8\xA6\x81\xE6\xB5\x8B\xE8\xAF\x95\xE7\x9A\x84\xE4\xB8\xBB\xE6\x9C\xBA\xE5\x9C\xB0\xE5\x9D\x80";
    m_translations["zh_CN"]["ping_success"] = "\x50\x69\x6E\x67\x20\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["zh_CN"]["ping_failed"] = "\x50\x69\x6E\x67\x20\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["testing"] = "\xE6\xB5\x8B\xE8\xAF\x95\xE4\xB8\xAD\xE2\x80\xA6";
    m_translations["zh_CN"]["packet_size"] = "\xE5\x8C\x85\xE5\xA4\xA7\xE5\xB0\x8F";
    m_translations["zh_CN"]["continuous_ping"] = "\xE4\xB8\x80\xE7\x9B\xB4\x20\x50\x69\x6E\x67";
    m_translations["zh_CN"]["stop_ping"] = "\xE5\x81\x9C\xE6\xAD\xA2";
    m_translations["zh_CN"]["close"] = "\xE5\x85\xB3\xE9\x97\xAD";
    m_translations["zh_CN"]["invalid_packet_size"] = "\xE5\x8C\x85\xE5\xA4\xA7\xE5\xB0\x8F\xE6\x97\xA0\xE6\x95\x88";
    m_translations["zh_CN"]["display_settings"] = "\xE6\x98\xBE\xE7\xA4\xBA\xE8\xAE\xBE\xE7\xBD\xAE";
    m_translations["zh_CN"]["apply_display_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE6\x98\xBE\xE7\xA4\xBA\xE8\xAE\xBE\xE7\xBD\xAE\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["apply_brightness_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE4\xBA\xAE\xE5\xBA\xA6\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["screen_resolution"] = "\xE5\xB1\x8F\xE5\xB9\x95\xE5\x88\x86\xE8\xBE\xA8\xE7\x8E\x87";
    m_translations["zh_CN"]["screen_rotation"] = "\xE5\xB1\x8F\xE5\xB9\x95\xE6\x97\x8B\xE8\xBD\xAC";
    m_translations["zh_CN"]["brightness"] = "\xE4\xBA\xAE\xE5\xBA\xA6";
    m_translations["zh_CN"]["audio_settings"] = "\xE5\xA3\xB0\xE9\x9F\xB3";
    m_translations["zh_CN"]["volume"] = "\xE9\x9F\xB3\xE9\x87\x8F";
    m_translations["zh_CN"]["microphone"] = "\xE9\xBA\xA6\xE5\x85\x8B\xE9\xA3\x8E";
    m_translations["zh_CN"]["mute"] = "\xE9\x9D\x99\xE9\x9F\xB3";
    m_translations["zh_CN"]["apply_audio_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE5\xA3\xB0\xE9\x9F\xB3\xE8\xAE\xBE\xE7\xBD\xAE\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["resolution_follow_display"] = "\xE8\xB7\x9F\xE9\x9A\x8F\xE6\x98\xBE\xE7\xA4\xBA\xE5\x99\xA8";
    m_translations["zh_CN"]["date_time_settings"] = "\xE6\x97\xA5\xE6\x9C\x9F\xE4\xB8\x8E\xE6\x97\xB6\xE9\x97\xB4";
    m_translations["zh_CN"]["time_zone"] = "\xE6\x97\xB6\xE5\x8C\xBA";
    m_translations["zh_CN"]["date"] = "\xE6\x97\xA5\xE6\x9C\x9F";
    m_translations["zh_CN"]["time"] = "\xE6\x97\xB6\xE9\x97\xB4";
    m_translations["zh_CN"]["enable_ntp"] = "\xE5\x90\xAF\xE7\x94\xA8 NTP";
    m_translations["zh_CN"]["invalid_ntp_server"] = "NTP \xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8\xE5\x9C\xB0\xE5\x9D\x80\xE6\x97\xA0\xE6\x95\x88";
    m_translations["zh_CN"]["apply_datetime_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE6\x97\xA5\xE6\x9C\x9F\xE4\xB8\x8E\xE6\x97\xB6\xE9\x97\xB4\xE5\xA4\xB1\xE8\xB4\xA5";
    m_translations["zh_CN"]["ntp_server"] = "\x4E\x54\x50\x20\xE6\x9C\x8D\xE5\x8A\xA1\xE5\x99\xA8";
    m_translations["zh_CN"]["cpu"] = "CPU";
    m_translations["zh_CN"]["memory"] = "\xE5\x86\x85\xE5\xAD\x98";
    m_translations["zh_CN"]["disk"] = "\xE7\xA1\xAC\xE7\x9B\x98";
    m_translations["zh_CN"]["client_version"] = "\xE7\x89\x88\xE6\x9C\xAC";
    m_translations["zh_CN"]["unknown"] = "\xE6\x9C\xAA\xE7\x9F\xA5";
    m_translations["zh_CN"]["system_operations"] = "\xE7\xB3\xBB\xE7\xBB\x9F\xE6\x93\x8D\xE4\xBD\x9C";
    m_translations["zh_CN"]["shutdown"] = "\xE5\x85\xB3\xE6\x9C\xBA";
    m_translations["zh_CN"]["restart_system"] = "\xE9\x87\x8D\xE5\x90\xAF";
    m_translations["zh_CN"]["apply"] = "\xE5\xBA\x94\xE7\x94\xA8";
    m_translations["zh_CN"]["power_action_failed"] = "\xE7\x94\xB5\xE6\xBA\x90\xE6\x93\x8D\xE4\xBD\x9C\xE5\xA4\xB1\xE8\xB4\xA5\xE3\x80\x82";

    m_translations["zh_TW"]["title"] = "VDI \xE7\x99\xBB\xE5\x85\xA5";
    m_translations["zh_TW"]["server"] = "\xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8";
    m_translations["zh_TW"]["username"] = "\xE7\x94\xA8\xE6\x88\xB6\xE5\x90\x8D";
    m_translations["zh_TW"]["password"] = "\xE5\xAF\x86\xE7\xA2\xBC";
    m_translations["zh_TW"]["remember_password"] = "\xE8\xA8\x98\xE4\xBD\x8F\xE5\xAF\x86\xE7\xA2\xBC";
    m_translations["zh_TW"]["auto_login"] = "\xE8\x87\xAA\xE5\x8B\x95\xE7\x99\xBB\xE5\x85\xA5";
    m_translations["zh_TW"]["login"] = "\xE7\x99\xBB\xE5\x85\xA5";
    m_translations["zh_TW"]["logging_in"] = "\xE7\x99\xBB\xE5\x85\xA5\xE4\xB8\xAD...";
    m_translations["zh_TW"]["network_error"] = "\xE7\xB6\xB2\xE8\xB7\xAF\xE9\x8C\xAF\xE8\xAA\xA4\xEF\xBC\x8C\xE8\xAB\x8B\xE6\xAA\xA2\xE6\x9F\xA5\xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8\xE5\x9C\xB0\xE5\x9D\x80";
    m_translations["zh_TW"]["alert_title"] = "\xE6\x8F\x90\xE7\xA4\xBA";
    m_translations["zh_TW"]["enter_server_address"] = "\xE8\xAB\x8B\xE8\xBC\xB8\xE5\x85\xA5\xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8\xE5\x9C\xB0\xE5\x9D\x80";
    m_translations["zh_TW"]["enter_username"] = "\xE8\xAB\x8B\xE8\xBC\xB8\xE5\x85\xA5\xE7\x94\xA8\xE6\x88\xB6\xE5\x90\x8D";
    m_translations["zh_TW"]["enter_password"] = "\xE8\xAB\x8B\xE8\xBC\xB8\xE5\x85\xA5\xE5\xAF\x86\xE7\xA2\xBC";
    m_translations["zh_TW"]["success"] = "\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["zh_TW"]["login_success"] = "\xE7\x99\xBB\xE5\x85\xA5\xE6\x88\x90\xE5\x8A\x9F\xEF\xBC\x81";
    m_translations["zh_TW"]["login_failed"] = "\xE7\x99\xBB\xE5\x85\xA5\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["server_unreachable"] = "\xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8\xE4\xB8\x8D\xE5\x8F\xAF\xE9\x81\x94";
    m_translations["zh_TW"]["invalid_server_format"] = "\xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8\xE5\x9C\xB0\xE5\x9D\x80\xE6\xA0\xBC\xE5\xBC\x8F\xE9\x8C\xAF\xE8\xAA\xA4\xE3\x80\x82\xE8\xAB\x8B\xE8\xBC\xB8\xE5\x85\xA5\xE7\xB6\xB2\xE5\x9F\x9F\xE5\x90\x8D\xE7\xA8\xB1\xE6\x88\x96IP\xE4\xBD\x8D\xE5\x9D\x80\xEF\xBC\x88\xE5\xA6\x82\xEF\xBC\x9Avdi.example.com \xE6\x88\x96 192.168.1.60\xEF\xBC\x89";
    m_translations["zh_TW"]["invalid_username_password"] = "\xE8\xBC\xB8\xE5\x85\xA5\xE7\x9A\x84\xE7\x94\xA8\xE6\x88\xB6\xE5\x90\x8D\xE6\x88\x96\xE5\xAF\x86\xE7\xA2\xBC\xE6\x9C\x89\xE8\xAA\xA4\xEF\xBC\x8C\xE8\xAB\x8B\xE9\x87\x8D\xE6\x96\xB0\xE8\xBC\xB8\xE5\x85\xA5";
    m_translations["zh_TW"]["account_locked"] = "\xE8\xB4\x88\xE6\x88\xB6\xE5\xB7\xB2\xE9\x8E\x96\xE5\xAE\x9A\xEF\xBC\x8C\xE8\xAB\x8B 30 \xE5\x88\x86\xE9\x90\x98\xE5\xBE\x8C\xE5\x86\x8D\xE8\xA9\xA6";
    m_translations["zh_TW"]["token_expired"] = "Token\xE5\xB7\xB2\xE9\x81\x8E\xE6\x9C\x9F\xEF\xBC\x8C\xE8\xAB\x8B\xE9\x87\x8D\xE6\x96\xB0\xE7\x99\xBB\xE5\x85\xA5";
    m_translations["zh_TW"]["vm_list_title"] = "\xE8\x99\x9B\xE6\x93\xAC\xE6\xA9\x9F\xE5\x88\x97\xE8\xA1\xA8";
    m_translations["zh_TW"]["back"] = "\xE8\xBF\x94\xE5\x9B\x9E";
    m_translations["zh_TW"]["refresh"] = "\xE5\x88\xB7\xE6\x96\xB0";
    m_translations["zh_TW"]["server_error"] = "\xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8\xE9\x8C\xAF\xE8\xAA\xA4";
    m_translations["zh_TW"]["start"] = "\xE9\x96\x8B\xE6\xA9\x9F";
    m_translations["zh_TW"]["stop"] = "\xE9\x97\x9C\xE6\xA9\x9F";
    m_translations["zh_TW"]["restart"] = "\xE9\x87\x8D\xE5\x95\x9F";
    m_translations["zh_TW"]["restore"] = "\xE9\x82\x84\xE5\x8E\x9F";
    m_translations["zh_TW"]["start_vm"] = "\xE9\x96\x8B\xE6\xA9\x9F\xE8\x99\x9B\xE6\x93\xAC\xE6\xA9\x9F";
    m_translations["zh_TW"]["stop_vm"] = "\xE9\x97\x9C\xE6\xA9\x9F\xE8\x99\x9B\xE6\x93\xAC\xE6\xA9\x9F";
    m_translations["zh_TW"]["restart_vm"] = "\xE9\x87\x8D\xE5\x95\x9F\xE8\x99\x9B\xE6\x93\xAC\xE6\xA9\x9F";
    m_translations["zh_TW"]["restore_vm"] = "\xE9\x82\x84\xE5\x8E\x9F\xE8\x99\x9B\xE6\x93\xAC\xE6\xA9\x9F";
    m_translations["zh_TW"]["connect"] = "\xE9\x80\xA3\xE6\x8E\xA5";
    m_translations["zh_TW"]["connect_vm"] = "\xE9\x80\xA3\xE6\x8E\xA5";
    m_translations["zh_TW"]["connect_failed"] = "\xE9\x80\xA3\xE6\x8E\xA5\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["connect_success"] = "\xE9\x80\xA3\xE6\x8E\xA5\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["zh_TW"]["disconnect"] = "\xE7\xB5\x90\xE6\x9D\x9F\xE9\x80\xA3\xE6\x8E\xA5";
    m_translations["zh_TW"]["status_running"] = "\xE9\x81\x8B\xE8\xA1\x8C\xE4\xB8\xAD";
    m_translations["zh_TW"]["status_stopped"] = "\xE5\xB7\xB2\xE9\x97\x9C\xE6\xA9\x9F";
    m_translations["zh_TW"]["status_paused"] = "\xE5\xB7\xB2\xE6\x9A\xAB\xE5\x81\x9C";
    m_translations["zh_TW"]["status_unknown"] = "\xE6\x9C\xAA\xE7\x9F\xA5";
    m_translations["zh_TW"]["change_password"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE5\xAF\x86\xE7\xA2\xBC";
    m_translations["zh_TW"]["enter_new_password"] = "\xE8\xAB\x8B\xE8\xBC\xB8\xE5\x85\xA5\xE6\x96\xB0\xE5\xAF\x86\xE7\xA2\xBC:";
    m_translations["zh_TW"]["enter_new_password_again"] = "\xE8\xAB\x8B\xE5\x86\x8D\xE6\xAC\xA1\xE8\xBC\xB8\xE5\x85\xA5\xE6\x96\xB0\xE5\xAF\x86\xE7\xA2\xBC:";
    m_translations["zh_TW"]["confirm"] = "\xE7\xA2\xBA\xE5\xAE\x9A";
    m_translations["zh_TW"]["cancel"] = "\xE5\x8F\x96\xE6\xB6\x88";
    m_translations["zh_TW"]["password_cannot_be_empty"] = "\xE5\xAF\x86\xE7\xA2\xBC\xE4\xB8\x8D\xE8\x83\xBD\xE7\x82\xBA\xE7\xA9\xBA";
    m_translations["zh_TW"]["passwords_do_not_match"] = "\xE5\x85\xA9\xE6\xAC\xA1\xE8\xBC\xB8\xE5\x85\xA5\xE7\x9A\x84\xE5\xAF\x86\xE7\xA2\xBC\xE4\xB8\x8D\xE4\xB8\x80\xE8\x87\xB4";
    m_translations["zh_TW"]["change_password_success"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE5\xAF\x86\xE7\xA2\xBC\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["zh_TW"]["change_password_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE5\xAF\x86\xE7\xA2\xBC\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["please_login_first"] = "\xE8\xAB\x8B\xE5\x85\x88\xE7\x99\xBB\xE5\x85\xA5";
    m_translations["zh_TW"]["network_error_try_again"] = "\xE7\xB6\xB2\xE8\xB7\xAF\xE9\x8C\xAF\xE8\xAA\xA4\xEF\xBC\x8C\xE8\xAB\x8B\xE7\xA8\x8D\xE5\xBE\x8C\xE9\x87\x8D\xE8\xA9\xA6";
    m_translations["zh_TW"]["server_response_error"] = "\xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8\xE6\x87\x89\xE7\xAD\x94\xE6\xA0\xBC\xE5\xBC\x8F\xE9\x8C\xAF\xE8\xAA\xA4";
    m_translations["zh_TW"]["settings"] = "\xE8\xA8\xAD\xE5\xAE\x9A";
    m_translations["zh_TW"]["general_settings"] = "\xE9\x80\x9A\xE7\x94\xA8";
    m_translations["zh_TW"]["language"] = "\xE8\xAA\x9E\xE8\xA8\x80";
    m_translations["zh_TW"]["network_settings"] = "\xE7\xB6\xB2\xE8\xB7\xAF\xE8\xA8\xAD\xE5\xAE\x9A";
    m_translations["zh_TW"]["enable_ssh"] = "\xE5\x95\x9F\xE7\x94\xA8 SSH";
    m_translations["zh_TW"]["ssh_service"] = "\x53\x53\x48\x20\xE6\x9C\x8D\xE5\x8B\x99";
    m_translations["zh_TW"]["apply_ssh_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9 SSH \xE6\x9C\x8D\xE5\x8B\x99\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["ping_test"] = "\x50\x69\x6E\x67\x20\xE5\x81\xB5\xE6\xB8\xAC";
    m_translations["zh_TW"]["test"] = "\xE6\xB8\xAC\xE8\xA9\xA6";
    m_translations["zh_TW"]["dhcp"] = "\x44\x48\x43\x50";
    m_translations["zh_TW"]["static_ip"] = "\xE9\x9D\x9C\xE6\x85\x8B\x20\x49\x50";
    m_translations["zh_TW"]["ip_address"] = "\x49\x50\x20\xE4\xBD\x8D\xE5\x9D\x80";
    m_translations["zh_TW"]["subnet_mask"] = "\xE5\xAD\x90\xE7\xB6\xB2\xE8\xB7\xAF\xE9\x81\xAE\xE7\xBD\xA9";
    m_translations["zh_TW"]["gateway"] = "\xE9\x96\x98\xE9\x81\x93";
    m_translations["zh_TW"]["dns_server"] = "\x44\x4E\x53\x20\xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8";
    m_translations["zh_TW"]["network_interface"] = "\xE7\xB6\xB2\xE8\xB7\xAF\xE5\x8D\xA1";
    m_translations["zh_TW"]["no_ethernet_device"] = "\xE6\x9C\xAA\xE5\x81\xB5\xE6\xB8\xAC\xE5\x88\xB0\xE6\x9C\x89\xE7\xB7\x9A\xE7\xB6\xB2\xE8\xB7\xAF\xE5\x8D\xA1";
    m_translations["zh_TW"]["invalid_ip"] = "\x49\x50\x20\xE4\xBD\x8D\xE5\x9D\x80\xE6\xA0\xBC\xE5\xBC\x8F\xE4\xB8\x8D\xE6\xAD\xA3\xE7\xA2\xBA";
    m_translations["zh_TW"]["invalid_gateway"] = "\xE9\x96\x98\xE9\x81\x93\xE4\xBD\x8D\xE5\x9D\x80\xE6\xA0\xBC\xE5\xBC\x8F\xE4\xB8\x8D\xE6\xAD\xA3\xE7\xA2\xBA";
    m_translations["zh_TW"]["invalid_dns"] = "\x44\x4E\x53\x20\xE4\xBD\x8D\xE5\x9D\x80\xE6\xA0\xBC\xE5\xBC\x8F\xE4\xB8\x8D\xE6\xAD\xA3\xE7\xA2\xBA";
    m_translations["zh_TW"]["gateway_not_in_subnet"] = "\xE9\x96\x98\xE9\x81\x93\xE8\x88\x87\x20\x49\x50\x20\xE4\xBD\x8D\xE5\x9D\x80\xE4\xB8\x8D\xE5\x9C\xA8\xE5\x90\x8C\xE4\xB8\x80\xE7\xB6\xB2\xE6\xAE\xB5";
    m_translations["zh_TW"]["apply_network_failed"] = "\xE7\xB6\xB2\xE8\xB7\xAF\xE8\xA8\xAD\xE5\xAE\x9A\xE5\xA5\x97\xE7\x94\xA8\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["ping_enter_host"] = "\xE8\xAB\x8B\xE8\xBC\xB8\xE5\x85\xA5\xE8\xA6\x81\xE6\xB8\xAC\xE8\xA9\xA6\xE7\x9A\x84\xE4\xB8\xBB\xE6\xA9\x9F\xE4\xBD\x8D\xE5\x9D\x80";
    m_translations["zh_TW"]["ping_success"] = "\x50\x69\x6E\x67\x20\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["zh_TW"]["ping_failed"] = "\x50\x69\x6E\x67\x20\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["testing"] = "\xE6\xB8\xAC\xE8\xA9\xA6\xE4\xB8\xAD\xE2\x80\xA6";
    m_translations["zh_TW"]["packet_size"] = "\xE5\xB0\x81\xE5\x8C\x85\xE5\xA4\xA7\xE5\xB0\x8F";
    m_translations["zh_TW"]["continuous_ping"] = "\xE6\x8C\x81\xE7\xBA\x8C\x20\x50\x69\x6E\x67";
    m_translations["zh_TW"]["stop_ping"] = "\xE5\x81\x9C\xE6\xAD\xA2";
    m_translations["zh_TW"]["close"] = "\xE9\x97\x9C\xE9\x96\x89";
    m_translations["zh_TW"]["invalid_packet_size"] = "\xE5\xB0\x81\xE5\x8C\x85\xE5\xA4\xA7\xE5\xB0\x8F\xE7\x84\xA1\xE6\x95\x88";
    m_translations["zh_TW"]["display_settings"] = "\xE9\xA1\xAF\xE7\xA4\xBA\xE8\xA8\xAD\xE5\xAE\x9A";
    m_translations["zh_TW"]["apply_display_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE9\xA1\xAF\xE7\xA4\xBA\xE8\xA8\xAD\xE5\xAE\x9A\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["apply_brightness_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE4\xBA\xAE\xE5\xBA\xA6\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["screen_resolution"] = "\xE8\x9E\xA2\xE5\xB9\x95\xE8\xA7\xA3\xE6\x9E\x90\xE5\xBA\xA6";
    m_translations["zh_TW"]["screen_rotation"] = "\xE8\x9E\xA2\xE5\xB9\x95\xE6\x97\x8B\xE8\xBD\x89";
    m_translations["zh_TW"]["brightness"] = "\xE4\xBA\xAE\xE5\xBA\xA6";
    m_translations["zh_TW"]["audio_settings"] = "\xE8\x81\xB2\xE9\x9F\xB3";
    m_translations["zh_TW"]["volume"] = "\xE9\x9F\xB3\xE9\x87\x8F";
    m_translations["zh_TW"]["microphone"] = "\xE9\xBA\xA5\xE5\x85\x8B\xE9\xA2\xA8";
    m_translations["zh_TW"]["mute"] = "\xE9\x9D\x9C\xE9\x9F\xB3";
    m_translations["zh_TW"]["apply_audio_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE9\x9F\xB3\xE8\xA8\x8A\xE8\xA8\xAD\xE5\xAE\x9A\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["resolution_follow_display"] = "\xE8\xB7\x9F\xE9\x9A\xA8\xE9\xA1\xAF\xE7\xA4\xBA\xE5\x99\xA8";
    m_translations["zh_TW"]["date_time_settings"] = "\xE6\x97\xA5\xE6\x9C\x9F\xE8\x88\x87\xE6\x99\x82\xE9\x96\x93";
    m_translations["zh_TW"]["time_zone"] = "\xE6\x99\x82\xE5\x8D\x80";
    m_translations["zh_TW"]["date"] = "\xE6\x97\xA5\xE6\x9C\x9F";
    m_translations["zh_TW"]["time"] = "\xE6\x99\x82\xE9\x96\x93";
    m_translations["zh_TW"]["enable_ntp"] = "\xE5\x95\x9F\xE7\x94\xA8 NTP";
    m_translations["zh_TW"]["invalid_ntp_server"] = "NTP \xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8\xE4\xBD\x8D\xE5\x9D\x80\xE7\x84\xA1\xE6\x95\x88";
    m_translations["zh_TW"]["apply_datetime_failed"] = "\xE4\xBF\xAE\xE6\x94\xB9\xE6\x97\xA5\xE6\x9C\x9F\xE8\x88\x87\xE6\x99\x82\xE9\x96\x93\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["zh_TW"]["ntp_server"] = "\x4E\x54\x50\x20\xE4\xBC\xBA\xE6\x9C\x8D\xE5\x99\xA8";
    m_translations["zh_TW"]["cpu"] = "CPU";
    m_translations["zh_TW"]["memory"] = "\xE8\xA8\x98\xE6\x86\xB6\xE9\xAB\x94";
    m_translations["zh_TW"]["disk"] = "\xE7\xA1\xAC\xE7\xA2\x9F";
    m_translations["zh_TW"]["client_version"] = "\xE7\x89\x88\xE6\x9C\xAC";
    m_translations["zh_TW"]["unknown"] = "\xE6\x9C\xAA\xE7\x9F\xA5";
    m_translations["zh_TW"]["system_operations"] = "\xE7\xB3\xBB\xE7\xB5\xB1\xE6\x93\x8D\xE4\xBD\x9C";
    m_translations["zh_TW"]["shutdown"] = "\xE9\x97\x9C\xE6\xA9\x9F";
    m_translations["zh_TW"]["restart_system"] = "\xE9\x87\x8D\xE6\x96\xB0\xE5\x95\x9F\xE5\x8B\x95";
    m_translations["zh_TW"]["apply"] = "\xE5\xA5\x97\xE7\x94\xA8";
    m_translations["zh_TW"]["power_action_failed"] = "\xE9\x9B\xBB\xE6\xBA\x90\xE6\x93\x8D\xE4\xBD\x9C\xE5\xA4\xB1\xE6\x95\x97\xE3\x80\x82";

    m_translations["ja_JP"]["title"] = "VDI \xE3\x83\xAD\xE3\x82\xB0\xE3\x82\xA4\xE3\x83\xB3";
    m_translations["ja_JP"]["server"] = "\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC";
    m_translations["ja_JP"]["username"] = "\xE3\x83\xA6\xE3\x83\xBC\xE3\x82\xB6\xE3\x83\xBC\xE5\x90\x8D";
    m_translations["ja_JP"]["password"] = "\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89";
    m_translations["ja_JP"]["remember_password"] = "\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x82\x92\xE4\xBF\x9D\xE5\xAD\x98";
    m_translations["ja_JP"]["auto_login"] = "\xE8\x87\xAA\xE5\x8B\x95\xE3\x83\xAD\xE3\x82\xB0\xE3\x82\xA4\xE3\x83\xB3";
    m_translations["ja_JP"]["login"] = "\xE3\x83\xAD\xE3\x82\xB0\xE3\x82\xA4\xE3\x83\xB3";
    m_translations["ja_JP"]["logging_in"] = "\xE3\x83\xAD\xE3\x82\xB0\xE3\x82\xA4\xE3\x83\xB3\xE4\xB8\xAD...";
    m_translations["ja_JP"]["network_error"] = "\xE3\x83\x8D\xE3\x83\x83\xE3\x83\x88\xE3\x83\xAF\xE3\x83\xBC\xE3\x82\xAF\xE3\x82\xA8\xE3\x83\xA9\xE3\x83\xBC\xE3\x80\x81\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC\xE3\x82\xA2\xE3\x83\x89\xE3\x83\xAC\xE3\x82\xB9\xE3\x82\x92\xE7\xA2\xBA\xE8\xAA\x8D\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["alert_title"] = "\xE8\xAD\xA6\xE5\x91\x8A";
    m_translations["ja_JP"]["enter_server_address"] = "\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC\xE3\x82\xA2\xE3\x83\x89\xE3\x83\xAC\xE3\x82\xB9\xE3\x82\x92\xE5\x85\xA5\xE5\x8A\x9B\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["enter_username"] = "\xE3\x83\xA6\xE3\x83\xBC\xE3\x82\xB6\xE3\x83\xBC\xE5\x90\x8D\xE3\x82\x92\xE5\x85\xA5\xE5\x8A\x9B\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["enter_password"] = "\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x82\x92\xE5\x85\xA5\xE5\x8A\x9B\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["success"] = "\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["ja_JP"]["login_success"] = "\xE3\x83\xAD\xE3\x82\xB0\xE3\x82\xA4\xE3\x83\xB3\xE6\x88\x90\xE5\x8A\x9F\xEF\xBC\x81";
    m_translations["ja_JP"]["login_failed"] = "\xE3\x83\xAD\xE3\x82\xB0\xE3\x82\xA4\xE3\x83\xB3\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["ja_JP"]["server_unreachable"] = "\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC\xE3\x81\xAB\xE6\x8E\xA5\xE7\xB6\x9A\xE3\x81\xA7\xE3\x81\x8D\xE3\x81\xBE\xE3\x81\x9B\xE3\x82\x93";
    m_translations["ja_JP"]["invalid_server_format"] = "\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC\xE3\x82\xA2\xE3\x83\x89\xE3\x83\xAC\xE3\x82\xB9\xE3\x81\xAE\xE5\xBD\xA2\xE5\xBC\x8F\xE3\x81\x8C\xE7\x84\xA1\xE5\x8A\xB9\xE3\x81\xA7\xE3\x81\x99\xE3\x80\x82\xE3\x83\x89\xE3\x83\xA1\xE3\x82\xA4\xE3\x83\xB3\xE3\x81\xBE\xE3\x81\x9F\xE3\x81\xAFIP\xE3\x82\xA2\xE3\x83\x89\xE3\x83\xAC\xE3\x82\xB9\xE3\x82\x92\xE5\x85\xA5\xE5\x8A\x9B\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84\xEF\xBC\x88\xE4\xBE\x8B\xEF\xBC\x9Avdi.example.com \xE3\x81\xBE\xE3\x81\x9F\xE3\x81\xAF 192.168.1.60\xEF\xBC\x89";
    m_translations["ja_JP"]["invalid_username_password"] = "\xE3\x83\xA6\xE3\x83\xBC\xE3\x82\xB6\xE3\x83\xBC\xE5\x90\x8D\xE3\x81\xBE\xE3\x81\x9F\xE3\x81\xAF\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x81\x8C\xE9\x96\x93\xE9\x81\x95\xE3\x81\xA3\xE3\x81\xA6\xE3\x81\x84\xE3\x81\xBE\xE3\x81\x99";
    m_translations["ja_JP"]["account_locked"] = "\xE3\x82\xA2\xE3\x82\xAB\xE3\x82\xA6\xE3\x83\xB3\xE3\x83\x88\xE3\x81\x8C\xE3\x83\xAD\xE3\x83\x83\xE3\x82\xAF\xE3\x81\x95\xE3\x82\x8C\xE3\x81\xA6\xE3\x81\x84\xE3\x81\xBE\xE3\x81\x99\xE3\x80\x82" "30\xE5\x88\x86\xE5\xBE\x8C\xE3\x81\xAB\xE5\x86\x8D\xE8\xA9\xA6\xE8\xA1\x8C\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["token_expired"] = "\xE3\x83\x88\xE3\x83\xBC\xE3\x82\xAF\xE3\x83\xB3\xE3\x81\xAE\xE6\x9C\x89\xE5\x8A\xB9\xE6\x9C\x9F\xE9\x99\x90\xE3\x81\x8C\xE5\x88\x87\xE3\x82\x8C\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F\xE3\x80\x82\xE5\x86\x8D\xE5\xBA\xA6\xE3\x83\xAD\xE3\x82\xB0\xE3\x82\xA4\xE3\x83\xB3\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["vm_list_title"] = "\xE4\xBB\xAE\xE6\x83\xB3\xE3\x83\x9E\xE3\x82\xB7\xE3\x83\xB3\xE4\xB8\x80\xE8\xA6\xA7";
    m_translations["ja_JP"]["back"] = "\xE6\x88\xBB\xE3\x82\x8B";
    m_translations["ja_JP"]["refresh"] = "\xE6\x9B\xB4\xE6\x96\xB0";
    m_translations["ja_JP"]["server_error"] = "\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC\xE3\x82\xA8\xE3\x83\xA9\xE3\x83\xBC";
    m_translations["ja_JP"]["start"] = "\xE8\xB5\xB7\xE5\x8B\x95";
    m_translations["ja_JP"]["stop"] = "\xE3\x82\xB7\xE3\x83\xA3\xE3\x83\x83\xE3\x83\x88\xE3\x83\x80\xE3\x82\xA6\xE3\x83\xB3";
    m_translations["ja_JP"]["restart"] = "\xE5\x86\x8D\xE8\xB5\xB7\xE5\x8B\x95";
    m_translations["ja_JP"]["restore"] = "\xE5\xBE\xA9\xE5\x85\x83";
    m_translations["ja_JP"]["connect"] = "\xE6\x8E\xA5\xE7\xB6\x9A";
    m_translations["ja_JP"]["start_vm"] = "\xE4\xBB\xAE\xE6\x83\xB3\xE3\x83\x9E\xE3\x82\xB7\xE3\x83\xB3\xE3\x82\x92\xE8\xB5\xB7\xE5\x8B\x95";
    m_translations["ja_JP"]["stop_vm"] = "\xE4\xBB\xAE\xE6\x83\xB3\xE3\x83\x9E\xE3\x82\xB7\xE3\x83\xB3\xE3\x82\x92\xE5\x81\x9C\xE6\xAD\xA2";
    m_translations["ja_JP"]["restart_vm"] = "\xE4\xBB\xAE\xE6\x83\xB3\xE3\x83\x9E\xE3\x82\xB7\xE3\x83\xB3\xE3\x82\x92\xE5\x86\x8D\xE8\xB5\xB7\xE5\x8B\x95";
    m_translations["ja_JP"]["restore_vm"] = "\xE4\xBB\xAE\xE6\x83\xB3\xE3\x83\x9E\xE3\x82\xB7\xE3\x83\xB3\xE3\x82\x92\xE5\xBE\xA9\xE5\x85\x83";
    m_translations["ja_JP"]["connect_vm"] = "\xE6\x8E\xA5\xE7\xB6\x9A";
    m_translations["ja_JP"]["connect_failed"] = "\xE6\x8E\xA5\xE7\xB6\x9A\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["ja_JP"]["connect_success"] = "\xE6\x8E\xA5\xE7\xB6\x9A\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["ja_JP"]["disconnect"] = "\xE6\x8E\xA5\xE7\xB6\x9A\xE3\x82\x92\xE7\xB5\x82\xE4\xBA\x86";
    m_translations["ja_JP"]["status_running"] = "\xE5\xAE\x9F\xE8\xA1\x8C\xE4\xB8\xAD";
    m_translations["ja_JP"]["status_stopped"] = "\xE5\x81\x9C\xE6\xAD\xA2\xE4\xB8\xAD";
    m_translations["ja_JP"]["status_paused"] = "\xE4\xB8\x80\xE6\x99\x82\xE5\x81\x9C\xE6\xAD\xA2";
    m_translations["ja_JP"]["status_unknown"] = "\xE4\xB8\x8D\xE6\x98\x8E";
    m_translations["ja_JP"]["change_password"] = "\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x82\x92\xE5\xA4\x89\xE6\x9B\xB4";
    m_translations["ja_JP"]["enter_new_password"] = "\xE6\x96\xB0\xE3\x81\x97\xE3\x81\x84\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x82\x92\xE5\x85\xA5\xE5\x8A\x9B\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84:";
    m_translations["ja_JP"]["enter_new_password_again"] = "\xE6\x96\xB0\xE3\x81\x97\xE3\x81\x84\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x82\x92\xE5\x86\x8D\xE5\xBA\xA6\xE5\x85\xA5\xE5\x8A\x9B\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84:";
    m_translations["ja_JP"]["confirm"] = "\xE7\xA2\xBA\xE8\xAA\x8D";
    m_translations["ja_JP"]["cancel"] = "\xE3\x82\xAD\xE3\x83\xA3\xE3\x83\xB3\xE3\x82\xBB\xE3\x83\xAB";
    m_translations["ja_JP"]["password_cannot_be_empty"] = "\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x82\x92\xE5\x85\xA5\xE5\x8A\x9B\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["passwords_do_not_match"] = "\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x81\x8C\xE4\xB8\x80\xE8\x87\xB4\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x9B\xE3\x82\x93";
    m_translations["ja_JP"]["change_password_success"] = "\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x81\xAE\xE5\xA4\x89\xE6\x9B\xB4\xE3\x81\xAB\xE6\x88\x90\xE5\x8A\x9F\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F";
    m_translations["ja_JP"]["change_password_failed"] = "\xE3\x83\x91\xE3\x82\xB9\xE3\x83\xAF\xE3\x83\xBC\xE3\x83\x89\xE3\x81\xAE\xE5\xA4\x89\xE6\x9B\xB4\xE3\x81\xAB\xE5\xA4\xB1\xE6\x95\x97\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F";
    m_translations["ja_JP"]["please_login_first"] = "\xE3\x81\xBE\xE3\x81\x9A\xE3\x83\xAD\xE3\x82\xB0\xE3\x82\xA4\xE3\x83\xB3\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["network_error_try_again"] = "\xE3\x83\x8D\xE3\x83\x83\xE3\x83\x88\xE3\x83\xAF\xE3\x83\xBC\xE3\x82\xAF\xE3\x82\xA8\xE3\x83\xA9\xE3\x83\xBC\xE3\x81\x8C\xE7\x99\xBA\xE7\x94\x9F\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F\xE3\x80\x82\xE5\xBE\x8C\xE3\x81\xA7\xE3\x82\x82\xE3\x81\x86\xE4\xB8\x80\xE5\xBA\xA6\xE3\x81\x8A\xE8\xA9\xA6\xE3\x81\x97\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["server_response_error"] = "\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC\xE3\x81\xAE\xE5\xBF\x9C\xE7\xAD\x94\xE5\xBD\xA2\xE5\xBC\x8F\xE3\x81\x8C\xE6\xAD\xA3\xE3\x81\x97\xE3\x81\x8F\xE3\x81\x82\xE3\x82\x8A\xE3\x81\xBE\xE3\x81\x9B\xE3\x82\x93";
    m_translations["ja_JP"]["settings"] = "\xE8\xA8\xAD\xE5\xAE\x9A";
    m_translations["ja_JP"]["general_settings"] = "\xE4\xB8\x80\xE8\x88\xAC";
    m_translations["ja_JP"]["language"] = "\xE8\xA8\x80\xE8\xAA\x9E";
    m_translations["ja_JP"]["network_settings"] = "\xE3\x83\x8D\xE3\x83\x83\xE3\x83\x88\xE3\x83\xAF\xE3\x83\xBC\xE3\x82\xAF\xE8\xA8\xAD\xE5\xAE\x9A";
    m_translations["ja_JP"]["enable_ssh"] = "\x53\x53\x48\x20\xE6\x9C\x89\xE5\x8A\xB9\xE5\x8C\x96";
    m_translations["ja_JP"]["ssh_service"] = "\x53\x53\x48\x20\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x93\xE3\x82\xB9";
    m_translations["ja_JP"]["apply_ssh_failed"] = "SSH \xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x93\xE3\x82\xB9\xE3\x81\xAE\xE5\xA4\x89\xE6\x9B\xB4\xE3\x81\xAB\xE5\xA4\xB1\xE6\x95\x97\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F";
    m_translations["ja_JP"]["ping_test"] = "\x50\x69\x6E\x67\x20\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88";
    m_translations["ja_JP"]["test"] = "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88";
    m_translations["ja_JP"]["dhcp"] = "\x44\x48\x43\x50";
    m_translations["ja_JP"]["static_ip"] = "\xE9\x9D\x99\xE7\x9A\x84\x49\x50";
    m_translations["ja_JP"]["ip_address"] = "\x49\x50\x20\xE3\x82\xA2\xE3\x83\x89\xE3\x83\xAC\xE3\x82\xB9";
    m_translations["ja_JP"]["subnet_mask"] = "\xE3\x82\xB5\xE3\x83\x96\xE3\x83\x8D\xE3\x83\x83\xE3\x83\x88\xE3\x83\x9E\xE3\x82\xB9\xE3\x82\xAF";
    m_translations["ja_JP"]["gateway"] = "\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\x88\xE3\x82\xA6\xE3\x82\xA7\xE3\x82\xA4";
    m_translations["ja_JP"]["dns_server"] = "\x44\x4E\x53\x20\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC";
    m_translations["ja_JP"]["network_interface"] = "\xE3\x83\x8D\xE3\x83\x83\xE3\x83\x88\xE3\x83\xAF\xE3\x83\xBC\xE3\x82\xAF\xE3\x82\xA4\xE3\x83\xB3\xE3\x82\xBF\xE3\x83\xBC\xE3\x83\x95\xE3\x82\xA7\xE3\x83\xBC\xE3\x82\xB9";
    m_translations["ja_JP"]["no_ethernet_device"] = "\xE6\x9C\x89\xE7\xB7\x9A\xE3\x83\x8D\xE3\x83\x83\xE3\x83\x88\xE3\x83\xAF\xE3\x83\xBC\xE3\x82\xAF\xE3\x82\xAB\xE3\x83\xBC\xE3\x83\x89\xE3\x81\x8C\xE8\xA6\x8B\xE3\x81\xA4\xE3\x81\x8B\xE3\x82\x8A\xE3\x81\xBE\xE3\x81\x9B\xE3\x82\x93";
    m_translations["ja_JP"]["invalid_ip"] = "\x49\x50\x20\xE3\x82\xA2\xE3\x83\x89\xE3\x83\xAC\xE3\x82\xB9\xE3\x81\xAE\xE5\xBD\xA2\xE5\xBC\x8F\xE3\x81\x8C\xE6\xAD\xA3\xE3\x81\x97\xE3\x81\x8F\xE3\x81\x82\xE3\x82\x8A\xE3\x81\xBE\xE3\x81\x9B\xE3\x82\x93";
    m_translations["ja_JP"]["invalid_gateway"] = "\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\x88\xE3\x82\xA6\xE3\x82\xA7\xE3\x82\xA4\xE3\x81\xAE\xE5\xBD\xA2\xE5\xBC\x8F\xE3\x81\x8C\xE6\xAD\xA3\xE3\x81\x97\xE3\x81\x8F\xE3\x81\x82\xE3\x82\x8A\xE3\x81\xBE\xE3\x81\x9B\xE3\x82\x93";
    m_translations["ja_JP"]["invalid_dns"] = "\x44\x4E\x53\x20\xE3\x82\xA2\xE3\x83\x89\xE3\x83\xAC\xE3\x82\xB9\xE3\x81\xAE\xE5\xBD\xA2\xE5\xBC\x8F\xE3\x81\x8C\xE6\xAD\xA3\xE3\x81\x97\xE3\x81\x8F\xE3\x81\x82\xE3\x82\x8A\xE3\x81\xBE\xE3\x81\x9B\xE3\x82\x93";
    m_translations["ja_JP"]["gateway_not_in_subnet"] = "\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\x88\xE3\x82\xA6\xE3\x82\xA7\xE3\x82\xA4\xE3\x81\xA8\x20\x49\x50\x20\xE3\x82\xA2\xE3\x83\x89\xE3\x83\xAC\xE3\x82\xB9\xE3\x81\x8C\xE5\x90\x8C\xE3\x81\x98\xE3\x82\xB5\xE3\x83\x96\xE3\x83\x8D\xE3\x83\x83\xE3\x83\x88\xE3\x81\xAB\xE3\x81\x82\xE3\x82\x8A\xE3\x81\xBE\xE3\x81\x9B\xE3\x82\x93";
    m_translations["ja_JP"]["apply_network_failed"] = "\xE3\x83\x8D\xE3\x83\x83\xE3\x83\x88\xE3\x83\xAF\xE3\x83\xBC\xE3\x82\xAF\xE8\xA8\xAD\xE5\xAE\x9A\xE3\x81\xAE\xE9\x81\xA9\xE7\x94\xA8\xE3\x81\xAB\xE5\xA4\xB1\xE6\x95\x97\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F";
    m_translations["ja_JP"]["ping_enter_host"] = "\x50\x69\x6E\x67\x20\xE5\x85\x88\xE3\x82\x92\xE5\x85\xA5\xE5\x8A\x9B\xE3\x81\x97\xE3\x81\xA6\xE3\x81\x8F\xE3\x81\xA0\xE3\x81\x95\xE3\x81\x84";
    m_translations["ja_JP"]["ping_success"] = "\x50\x69\x6E\x67\x20\xE6\x88\x90\xE5\x8A\x9F";
    m_translations["ja_JP"]["ping_failed"] = "\x50\x69\x6E\x67\x20\xE5\xA4\xB1\xE6\x95\x97";
    m_translations["ja_JP"]["testing"] = "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\xE4\xB8\xAD\xE2\x80\xA6";
    m_translations["ja_JP"]["packet_size"] = "\xE3\x83\x91\xE3\x82\xB1\xE3\x83\x83\xE3\x83\x88\xE3\x82\xB5\xE3\x82\xA4\xE3\x82\xBA";
    m_translations["ja_JP"]["continuous_ping"] = "\xE9\x80\xA3\xE7\xB6\x9A\x20\x50\x69\x6E\x67";
    m_translations["ja_JP"]["stop_ping"] = "\xE5\x81\x9C\xE6\xAD\xA2";
    m_translations["ja_JP"]["close"] = "\xE9\x96\x89\xE3\x81\x98\xE3\x82\x8B";
    m_translations["ja_JP"]["invalid_packet_size"] = "\xE3\x83\x91\xE3\x82\xB1\xE3\x83\x83\xE3\x83\x88\xE3\x82\xB5\xE3\x82\xA4\xE3\x82\xBA\xE3\x81\x8C\xE7\x84\xA1\xE5\x8A\xB9\xE3\x81\xA7\xE3\x81\x99";
    m_translations["ja_JP"]["display_settings"] = "\xE8\xA1\xA8\xE7\xA4\xBA\xE8\xA8\xAD\xE5\xAE\x9A";
    m_translations["ja_JP"]["apply_display_failed"] = "\xE8\xA1\xA8\xE7\xA4\xBA\xE8\xA8\xAD\xE5\xAE\x9A\xE3\x81\xAE\xE5\xA4\x89\xE6\x9B\xB4\xE3\x81\xAB\xE5\xA4\xB1\xE6\x95\x97\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F";
    m_translations["ja_JP"]["apply_brightness_failed"] = "\xE8\xBC\x9D\xE5\xBA\xA6\xE3\x81\xAE\xE5\xA4\x89\xE6\x9B\xB4\xE3\x81\xAB\xE5\xA4\xB1\xE6\x95\x97\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F";
    m_translations["ja_JP"]["screen_resolution"] = "\xE7\x94\xBB\xE9\x9D\xA2\xE8\xA7\xA3\xE5\x83\x8F\xE5\xBA\xA6";
    m_translations["ja_JP"]["screen_rotation"] = "\xE7\x94\xBB\xE9\x9D\xA2\xE5\x9B\x9E\xE8\xBB\xA2";
    m_translations["ja_JP"]["brightness"] = "\xE8\xBC\x9D\xE5\xBA\xA6";
    m_translations["ja_JP"]["audio_settings"] = "\xE3\x82\xAA\xE3\x83\xBC\xE3\x83\x87\xE3\x82\xA3\xE3\x82\xAA";
    m_translations["ja_JP"]["volume"] = "\xE9\x9F\xB3\xE9\x87\x8F";
    m_translations["ja_JP"]["microphone"] = "\xE3\x83\x9E\xE3\x82\xA4\xE3\x82\xAF";
    m_translations["ja_JP"]["mute"] = "\xE3\x83\x9F\xE3\x83\xA5\xE3\x83\xBC\xE3\x83\x88";
    m_translations["ja_JP"]["apply_audio_failed"] = "\xE3\x82\xAA\xE3\x83\xBC\xE3\x83\x87\xE3\x82\xA3\xE3\x82\xAA\xE8\xA8\xAD\xE5\xAE\x9A\xE3\x81\xAE\xE5\xA4\x89\xE6\x9B\xB4\xE3\x81\xAB\xE5\xA4\xB1\xE6\x95\x97\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F";
    m_translations["ja_JP"]["resolution_follow_display"] = "\xE3\x83\x87\xE3\x82\xA3\xE3\x82\xB9\xE3\x83\x97\xE3\x83\xAC\xE3\x82\xA4\xE3\x81\xAB\xE8\xBF\xBD\xE5\xBE\x93";
    m_translations["ja_JP"]["date_time_settings"] = "\xE6\x97\xA5\xE4\xBB\x98\xE3\x81\xA8\xE6\x99\x82\xE5\x88\xBB";
    m_translations["ja_JP"]["time_zone"] = "\xE3\x82\xBF\xE3\x82\xA4\xE3\x83\xA0\xE3\x82\xBE\xE3\x83\xBC\xE3\x83\xB3";
    m_translations["ja_JP"]["date"] = "\xE6\x97\xA5\xE4\xBB\x98";
    m_translations["ja_JP"]["time"] = "\xE6\x99\x82\xE5\x88\xBB";
    m_translations["ja_JP"]["enable_ntp"] = "\x4E\x54\x50\x20\xE6\x9C\x89\xE5\x8A\xB9\xE5\x8C\x96";
    m_translations["ja_JP"]["invalid_ntp_server"] = "NTP\x20\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC\xE3\x82\xA2\xE3\x83\x89\xE3\x83\xAC\xE3\x82\xB9\xE3\x81\x8C\xE7\x84\xA1\xE5\x8A\xB9\xE3\x81\xA7\xE3\x81\x99";
    m_translations["ja_JP"]["apply_datetime_failed"] = "\xE6\x97\xA5\xE4\xBB\x98\xE3\x81\xA8\xE6\x99\x82\xE5\x88\xBB\xE3\x81\xAE\xE5\xA4\x89\xE6\x9B\xB4\xE3\x81\xAB\xE5\xA4\xB1\xE6\x95\x97\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F";
    m_translations["ja_JP"]["ntp_server"] = "\x4E\x54\x50\x20\xE3\x82\xB5\xE3\x83\xBC\xE3\x83\x90\xE3\x83\xBC";
    m_translations["ja_JP"]["cpu"] = "CPU";
    m_translations["ja_JP"]["memory"] = "\xE3\x83\xA1\xE3\x83\xA2\xE3\x83\xAA";
    m_translations["ja_JP"]["disk"] = "\xE3\x83\x87\xE3\x82\xA3\xE3\x82\xB9\xE3\x82\xAF";
    m_translations["ja_JP"]["client_version"] = "\xE3\x83\x90\xE3\x83\xBC\xE3\x82\xB8\xE3\x83\xA7\xE3\x83\xB3";
    m_translations["ja_JP"]["unknown"] = "\xE4\xB8\x8D\xE6\x98\x8E";
    m_translations["ja_JP"]["system_operations"] = "\xE3\x82\xB7\xE3\x82\xB9\xE3\x83\x86\xE3\x83\xA0\xE6\x93\x8D\xE4\xBD\x9C";
    m_translations["ja_JP"]["shutdown"] = "\xE3\x82\xB7\xE3\x83\xA3\xE3\x83\x83\xE3\x83\x88\xE3\x83\x80\xE3\x82\xA6\xE3\x83\xB3";
    m_translations["ja_JP"]["restart_system"] = "\xE5\x86\x8D\xE8\xB5\xB7\xE5\x8B\x95";
    m_translations["ja_JP"]["apply"] = "\xE9\x81\xA9\xE7\x94\xA8";
    m_translations["ja_JP"]["power_action_failed"] = "\xE9\x9B\xBB\xE6\xBA\x90\xE6\x93\x8D\xE4\xBD\x9C\xE3\x81\xAB\xE5\xA4\xB1\xE6\x95\x97\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F\xE3\x80\x82";
}

// 更新应用语言
void LoginWindow::updateLanguage(const QString &languageCode)
{
    m_currentLanguage = languageCode;

    m_titleLabel->setText(translate("title"));
    m_serverEdit->setPlaceholderText(translate("server"));
    m_usernameEdit->setPlaceholderText(translate("username"));
    m_passwordEdit->setPlaceholderText(translate("password"));
    m_rememberPasswordCheckBox->setText(translate("remember_password"));
    m_autoLoginCheckBox->setText(translate("auto_login"));
    m_loginButton->setText(translate("login"));
    m_vmTitleLabel->setText(translate("vm_list_title"));
    m_backButton->setText(translate("back"));
    m_changePasswordButton->setText(translate("change_password"));
    m_refreshButton->setText(translate("refresh"));

    // 刷新图标按钮 tooltip 与电源菜单项文本（菜单已弹出时同步更新）
    if (m_settingsButton)
        m_settingsButton->setToolTip(translate("settings"));
    if (m_powerButton)
        m_powerButton->setToolTip(translate("system_operations"));
    if (m_powerShutdownAction)
        m_powerShutdownAction->setText(translate("shutdown"));
    if (m_powerRestartAction)
        m_powerRestartAction->setText(translate("restart_system"));

    // 更新所有虚拟机连接按钮的文本
    for (auto it = m_vmConnectButtons.begin(); it != m_vmConnectButtons.end(); ++it) {
        if (it.value()) {
            it.value()->setText(translate("connect"));
        }
    }

    // 保存语言设置
    saveSettings();
}

// 翻译文本
QString LoginWindow::translate(const QString &key)
{
    if (m_translations.contains(m_currentLanguage) && m_translations[m_currentLanguage].contains(key)) {
        return m_translations[m_currentLanguage][key];
    }
    return key;
}

// 启动心跳检测
void LoginWindow::startHeartbeat()
{
    if (m_heartbeatTimer) {
        stopHeartbeat();
    }

    m_heartbeatTimer = new QTimer(this);
    connect(m_heartbeatTimer, &QTimer::timeout, this, &LoginWindow::sendHeartbeat);
    m_heartbeatTimer->start(15000); // 15秒发送一次心跳

    // 立即发送一次心跳
    sendHeartbeat();
}

// 停止心跳检测
void LoginWindow::stopHeartbeat()
{
    if (m_heartbeatTimer) {
        m_heartbeatTimer->stop();
        delete m_heartbeatTimer;
        m_heartbeatTimer = nullptr;
    }
}

// 发送心跳请求
void LoginWindow::sendHeartbeat()
{
    if (m_token.isEmpty()) {
        return;
    }

    QString urlStr = buildApiUrl("api/v1/users/heartbeat");

    QUrl url(urlStr);
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", ("Bearer " + m_token).toUtf8());

    QSslConfiguration sslConfig = request.sslConfiguration();
    sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
    request.setSslConfiguration(sslConfig);

    QNetworkReply *reply = m_networkManager->post(request, QByteArray());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onHeartbeatReply(reply);
    });
}

// 处理心跳响应
void LoginWindow::onHeartbeatReply(QNetworkReply *reply)
{
    reply->deleteLater();

    if (reply->error() != QNetworkReply::NoError) {
        qWarning() << "Heartbeat error:" << reply->errorString();
        return;
    }

    QByteArray responseData = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(responseData);

    if (doc.isNull() || !doc.isObject()) {
        qWarning() << "Invalid heartbeat response";
        return;
    }

    QJsonObject json = doc.object();
    if (json.contains("code") && json["code"].toInt() == 0) {
        qInfo() << "Heartbeat successful";
    } else {
        qWarning() << "Heartbeat failed:" << json["message"].toString();
    }
}

// 构建API URL
QString LoginWindow::buildApiUrl(const QString &path)
{
    QString server = m_server.trimmed();

    if (!server.startsWith("https://") && !server.startsWith("http://")) {
        server = "https://" + server;
    }

    QUrl url(server);
    int port = url.port();

    if (port == -1) {
        port = 443;
    }

    QString host = url.host();
    if (host.isEmpty()) {
        host = server;
        if (host.startsWith("https://")) {
            host = host.mid(8);
        } else if (host.startsWith("http://")) {
            host = host.mid(7);
        }
    }

    QString result = "https://" + host + ":" + QString::number(port);
    if (!path.startsWith("/")) {
        result += "/";
    }
    result += path;
    return result;
}

// 加载保存的设置
void LoginWindow::loadSettings()
{
    QSettings settings("VDIClient", "Login");

    QString server = settings.value("server", "").toString();
    QString username = settings.value("username", "").toString();
    QString password = settings.value("password", "").toString();
    bool rememberPassword = settings.value("rememberPassword", false).toBool();
    bool autoLogin = settings.value("autoLogin", false).toBool();
    QString language = settings.value("language", "en_US").toString();

    if (!server.isEmpty()) {
        m_serverEdit->setText(server);
    }
    if (!username.isEmpty()) {
        m_usernameEdit->setText(username);
    }
    if (!password.isEmpty() && rememberPassword) {
        m_passwordEdit->setText(password);
    }
    m_rememberPasswordCheckBox->setChecked(rememberPassword);
    m_autoLoginCheckBox->setChecked(autoLogin);

    if (!language.isEmpty()) {
        updateLanguage(language);
    }
}

// 保存设置
void LoginWindow::saveSettings()
{
    QSettings settings("VDIClient", "Login");

    QString server = m_serverEdit->text().trimmed();
    QString username = m_usernameEdit->text().trimmed();
    QString password = m_passwordEdit->text();
    bool rememberPassword = m_rememberPasswordCheckBox->isChecked();
    bool autoLogin = m_autoLoginCheckBox->isChecked();

    settings.setValue("server", server);
    settings.setValue("username", username);

    if (rememberPassword) {
        settings.setValue("password", password);
    } else {
        settings.remove("password");
    }

    settings.setValue("rememberPassword", rememberPassword);
    settings.setValue("autoLogin", autoLogin);
    settings.setValue("language", m_currentLanguage);
}

bool LoginWindow::isTokenExpired(QNetworkReply *reply)
{
    int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    return statusCode == 401;
}

void LoginWindow::handleTokenExpired()
{
    qWarning() << "Token expired, returning to login page";
    m_token.clear();

    if (m_rdpProcess && m_rdpProcess->state() == QProcess::Running) {
        m_rdpProcess->terminate();
        if (!m_rdpProcess->waitForFinished(3000)) {
            m_rdpProcess->kill();
        }
    }

    m_stackedWidget->setCurrentIndex(0);

    if (m_statusLabel) {
        m_statusLabel->setText(translate("token_expired"));
        m_statusLabel->show();
    }

    if (m_loginButton) {
        m_loginButton->setEnabled(true);
        m_loginButton->setText(translate("login"));
    }
}
