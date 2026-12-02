// 查找本机 MySQL 客户端。只检查 PATH、系统登记和常见安装目录。
#include "ClientLocator.h"

#include <QDir>
#include <QStandardPaths>

#if defined(Q_OS_WIN)
#include <QRegularExpression>
#include <QSettings>
#include <qt_windows.h>
#include <string>
#endif

namespace mysqlimport {
namespace {

const auto MySqlProgram = QStringLiteral("mysql");

#if defined(Q_OS_WIN)
// 服务的 ImagePath 可能包含 %ProgramFiles% 等变量。交给 Windows 展开，不通过命令行解释。
QString expandServicePath(const QString &path)
{
    if (!path.contains(QLatin1Char('%'))) return path;
    const auto source = path.toStdWString();
    const DWORD size = ExpandEnvironmentStringsW(source.c_str(), nullptr, 0);
    if (size == 0) return {};
    std::wstring buffer(size, L'\0');
    const DWORD length = ExpandEnvironmentStringsW(source.c_str(), buffer.data(), size);
    if (length == 0 || length > size) return {};
    return QString::fromWCharArray(buffer.data(), length - 1);
}

// 提取服务端程序所在目录。MySQL ZIP 手工注册的服务也可能省略扩展名，后面可带服务名和参数。
QString serviceBinDirectory(const QString &imagePath)
{
    static const QRegularExpression serverCommand(
        QStringLiteral(R"cmd(^\s*(?:"([^"]*[\\/]mysqld(?:[.]exe)?)"|([^"]*?[\\/]mysqld(?:[.]exe)?))(?=\s|$))cmd"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = serverCommand.match(expandServicePath(imagePath));
    if (!match.hasMatch()) return {};
    const QString path = QDir::fromNativeSeparators(match.captured(match.capturedLength(1) > 0 ? 1 : 2));
    if (!QDir::isAbsolutePath(path)) return {};
    return QFileInfo(path).path();
}

// 按服务端程序名识别自定义服务名和已停止的服务。可找到随服务端放在同一目录的客户端。
QString findServiceClient()
{
    QSettings services(QStringLiteral(R"(HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services)"),
                       QSettings::NativeFormat);
    for (const auto &name : services.childGroups()) {
        const QString dir = serviceBinDirectory(services.value(name + QStringLiteral("/ImagePath")).toString());
        if (dir.isEmpty()) continue;
        const auto client = QStandardPaths::findExecutable(MySqlProgram, {dir});
        if (!client.isEmpty()) return client;
    }
    return {};
}

// 没注册服务的安装也可以被找到。只查看 Oracle 安装目录下的版本子目录，不扫描磁盘。
QString findProgramFilesClient()
{
    QStringList roots{qEnvironmentVariable("ProgramW6432"), qEnvironmentVariable("ProgramFiles"),
                      qEnvironmentVariable("ProgramFiles(x86)")};
    roots.removeDuplicates();
    for (const auto &root : roots) {
        if (root.isEmpty()) continue;
        const QDir mysql(QDir(root).filePath(QStringLiteral("MySQL")));
        const auto installs = mysql.entryInfoList({QStringLiteral("MySQL Server *")}, QDir::Dirs,
                                                 QDir::Name | QDir::Reversed);
        for (const auto &install : installs) {
            const QString bin = QDir(install.absoluteFilePath()).filePath(QStringLiteral("bin"));
            const auto client = QStandardPaths::findExecutable(MySqlProgram, {bin});
            if (!client.isEmpty()) return client;
        }
    }
    return {};
}
#endif

} // namespace

QString resolveClient(const QString &preferred)
{
    if (!preferred.isEmpty()) return preferred;
    if (const auto client = QStandardPaths::findExecutable(MySqlProgram); !client.isEmpty()) return client;

#if defined(Q_OS_WIN)
    if (const auto client = findServiceClient(); !client.isEmpty()) return client;
    return findProgramFilesClient();
#elif defined(Q_OS_MACOS)
    // Oracle 安装器与 Homebrew（包括未加入 PATH 的 mysql-client）使用这些位置。
    return QStandardPaths::findExecutable(MySqlProgram, {
        QStringLiteral("/usr/local/mysql/bin"), QStringLiteral("/opt/homebrew/bin"), QStringLiteral("/usr/local/bin"),
        QStringLiteral("/opt/homebrew/opt/mysql-client/bin"), QStringLiteral("/usr/local/opt/mysql-client/bin")});
#elif defined(Q_OS_LINUX)
    // 发行版的软件包与 Oracle 通用安装包使用这些位置。
    return QStandardPaths::findExecutable(MySqlProgram, {
        QStringLiteral("/usr/bin"), QStringLiteral("/usr/local/bin"),
        QStringLiteral("/usr/local/mysql/bin"), QStringLiteral("/opt/mysql/bin")});
#else
    return {};
#endif
}

} // namespace mysqlimport
