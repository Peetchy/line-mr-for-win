#include "call_install.h"

#include "a11y_log.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QTimer>

#include <windows.h>

namespace line_a11y {
namespace {

constexpr int kSyncIntervalMs = 30000;
const QLatin1StringView kDllName("line_a11y.dll");

// This DLL's own file.
QString selfPath()
{
	HMODULE self = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                        reinterpret_cast<LPCWSTR>(&selfPath), &self))
		return QString();
	wchar_t buf[MAX_PATH];
	const DWORD n = GetModuleFileNameW(self, buf, MAX_PATH);
	return n ? QDir::fromNativeSeparators(QString::fromWCharArray(buf, int(n))) : QString();
}

QByteArray fileHash(const QString &path)
{
	QFile f(path);
	if (!f.open(QIODevice::ReadOnly))
		return QByteArray();
	QCryptographicHash hash(QCryptographicHash::Sha256);
	if (!hash.addData(&f))
		return QByteArray();
	return hash.result();
}

// LINE's helper processes: Data\plugin\<name>\<version>\<name>.exe.
const QLatin1StringView kHelpers[] = { QLatin1StringView("LineCall"), QLatin1StringView("LineMediaPlayer") };

// LINE.exe is bin\current\LINE.exe; its helpers live in Data\plugin\<name>\<version>. A LINE
// installed elsewhere (Program Files) keeps its data in %LOCALAPPDATA%\LINE\Data.
QStringList helperRoots(QLatin1StringView helper)
{
	const QString plugin = QStringLiteral("/Data/plugin/") + helper;
	QStringList roots;
	QDir dir(QCoreApplication::applicationDirPath());
	if (dir.cdUp() && dir.cdUp())
		roots << QDir::cleanPath(dir.absolutePath() + plugin);
	const QString local = qEnvironmentVariable("LOCALAPPDATA");
	if (!local.isEmpty()) {
		const QString root = QDir::cleanPath(QDir::fromNativeSeparators(local) + QStringLiteral("/LINE") + plugin);
		if (!roots.contains(root, Qt::CaseInsensitive))
			roots << root;
	}
	return roots;
}

// Earlier builds moved aside because LineCall had them loaded; gone once LineCall has quit.
void removeOldCopies(const QDir &dir)
{
	const QStringList old = dir.entryList({ kDllName + QStringLiteral(".old*") }, QDir::Files);
	for (const QString &name : old)
		QFile::remove(dir.filePath(name));
}

// Copies `source` to `target` (replacing a loaded copy by moving it aside first).
bool installCopy(const QString &source, const QString &target)
{
	const QString temp = target + QStringLiteral(".new");
	QFile::remove(temp);
	if (!QFile::copy(source, temp)) {
		a11yLog("[call] could not copy the bridge to %s", qUtf8Printable(temp));
		return false;
	}
	if (QFile::exists(target) && !QFile::remove(target)) {
		// Windows before 10 1809 does not delete a DLL a process has loaded, but renames it.
		const QString aside = target + QStringLiteral(".old") + QString::number(QDateTime::currentMSecsSinceEpoch());
		if (!QFile::rename(target, aside)) {
			a11yLog("[call] %s is locked; not replaced", qUtf8Printable(target));
			QFile::remove(temp);
			return false;
		}
	}
	if (!QFile::rename(temp, target)) {
		a11yLog("[call] could not move the bridge into place at %s", qUtf8Printable(target));
		QFile::remove(temp);
		return false;
	}
	return true;
}

// The folder the helpers' Qt is told about (QT_PLUGIN_PATH); the bridge is in its platformthemes.
QString helperPluginDir()
{
	return bridgeDirectory() + QStringLiteral("helper-plugins");
}

// Copies of earlier builds inside the helpers' own folders: LINE 26.7 takes them for a damaged
// install (see call_install.h). A copy a running helper has loaded is moved aside (Windows lets a
// loaded DLL be renamed) and removed once that helper has quit; an emptied platformthemes folder
// goes too (LINE ships none there).
void removeCopiesFromHelperFolders()
{
	for (const QLatin1StringView helper : kHelpers) {
		for (const QString &root : helperRoots(helper)) {
			const QDir rootDir(root);
			const QStringList versions = rootDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
			for (const QString &version : versions) {
				const QString themes = rootDir.filePath(version + QStringLiteral("/platformthemes"));
				QDir themesDir(themes);
				if (!themesDir.exists())
					continue;
				removeOldCopies(themesDir);
				const QString copy = themesDir.filePath(kDllName);
				if (QFile::exists(copy) && !QFile::remove(copy))
					QFile::rename(copy, copy + QStringLiteral(".old") + QString::number(QDateTime::currentMSecsSinceEpoch()));
				if (themesDir.isEmpty() && QDir(rootDir.filePath(version)).rmdir(QStringLiteral("platformthemes")))
					a11yLog("[call] removed the bridge from %s %s (LINE checks that folder)",
					        qUtf8Printable(QString(helper)), qUtf8Printable(version));
			}
		}
	}
}

void syncCallBridges()
{
	static const QString self = selfPath();
	static const QByteArray selfHash = fileHash(self);
	removeCopiesFromHelperFolders();
	// Gone from LINE's folder (add-on removed, bridge disconnected): this LINE runs on until it quits.
	if (self.isEmpty() || selfHash.isEmpty() || !QFile::exists(self))
		return;
	const QString themes = helperPluginDir() + QStringLiteral("/platformthemes");
	QDir().mkpath(themes);
	const QDir themesDir(themes);
	removeOldCopies(themesDir);
	const QString target = themesDir.filePath(kDllName);
	if (QFileInfo(target).size() == QFileInfo(self).size() && fileHash(target) == selfHash)
		return;
	const bool existed = QFile::exists(target);
	if (installCopy(self, target))
		a11yLog("[call] %s the bridge for LINE's helper processes in %s (takes effect when each next starts)",
		        existed ? "updated" : "installed", qUtf8Printable(themes));
}

// LINE starts its helpers with its own environment: their Qt looks for plugins there too.
void pointHelpersAtBridge()
{
	const QString dir = QDir::toNativeSeparators(helperPluginDir());
	QString path = qEnvironmentVariable("QT_PLUGIN_PATH");
	if (path.split(u';', Qt::SkipEmptyParts).contains(dir, Qt::CaseInsensitive))
		return;
	path = path.isEmpty() ? dir : dir + u';' + path;
	if (SetEnvironmentVariableW(L"QT_PLUGIN_PATH", reinterpret_cast<const wchar_t *>(path.utf16())))
		a11yLog("[call] helper processes LINE starts will load the bridge from %s", qUtf8Printable(dir));
	else
		a11yLog("[call] could not set QT_PLUGIN_PATH (error %lu)", GetLastError());
}

} // namespace

void startCallBridgeSync(QObject *parent)
{
	syncCallBridges();
	pointHelpersAtBridge();
	auto *timer = new QTimer(parent);
	QObject::connect(timer, &QTimer::timeout, timer, [] { syncCallBridges(); });
	timer->start(kSyncIntervalMs);
}

} // namespace line_a11y
