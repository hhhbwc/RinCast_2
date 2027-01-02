// RinCast's setup and uninstaller: two small programs from this one file.
//
//   RinCast-<version>-Setup.exe            installs, with a window (or --quiet without one)
//   RinCast Setup.exe --pack <dir> <out>   build step: this program plus the files of <dir>
//   Uninstall RinCast.exe [--quiet]        removes it again (Apps > Installed apps runs this);
//                                          built with RC_UNINSTALLER
//
// The setup's files travel appended to it, and its steps are install.ps1 from the package, run
// hidden: the same one a manual install uses. The uninstaller build carries no payload; it runs
// uninstall.ps1 from the installed folder (the same step a manual uninstall uses, so the service
// removal, settings and the checks below stay in one place), after checking the installer marker
// and the admin-only ACL of the folder and the script.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <aclapi.h>
#include <dwmapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "../../streamer/src/version.h"

namespace fs = std::filesystem;

namespace {

constexpr char kMagic[8] = {'R', 'C', 'S', 'E', 'T', 'U', 'P', '1'};
constexpr wchar_t kUninstallKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\RinCast";
constexpr wchar_t kDownloadUrl[] = L"https://rincast.com/#download";

// ---- small helpers --------------------------------------------------------------------

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    if (len == 0) {
        // Windows PowerShell 5.1 writes localized error messages in the system ANSI/OEM codepage (e.g. GBK).
        cp = CP_ACP;
        len = MultiByteToWideChar(cp, 0, s.data(), int(s.size()), nullptr, 0);
        if (len == 0) return {};
    }
    std::wstring w(size_t(len), L'\0');
    MultiByteToWideChar(cp, cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0, s.data(), int(s.size()), w.data(), len);
    return w;
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    std::string s(WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), int(s.size()), nullptr, nullptr);
    return s;
}

enum class Lang { En, ZhCN, ZhTW, De, Es, Fr, Ja };

bool IsTraditionalChineseLocale(std::wstring_view localeName) {
    std::wstring lower;
    lower.reserve(localeName.size());
    for (wchar_t c : localeName) {
        if (c >= L'A' && c <= L'Z') c = wchar_t(c - L'A' + L'a');
        else if (c == L'_') c = L'-';
        lower.push_back(c);
    }
    return lower.find(L"zh-tw") != std::wstring::npos || lower.find(L"zh-hk") != std::wstring::npos ||
           lower.find(L"zh-mo") != std::wstring::npos || lower.find(L"zh-hant") != std::wstring::npos;
}

Lang DetectLangFrom(LANGID langId, std::wstring_view localeName) {
    const WORD primary = PRIMARYLANGID(langId);
    const WORD sub = SUBLANGID(langId);
    switch (primary) {
        case LANG_CHINESE:
            if (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG ||
                sub == SUBLANG_CHINESE_MACAU || IsTraditionalChineseLocale(localeName)) {
                return Lang::ZhTW;
            }
            return Lang::ZhCN;
        case LANG_GERMAN: return Lang::De;
        case LANG_SPANISH: return Lang::Es;
        case LANG_FRENCH: return Lang::Fr;
        case LANG_JAPANESE: return Lang::Ja;
        default: return Lang::En;
    }
}

Lang CurrentLang() {
    static const Lang lang = [] {
        wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
        GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH);
        return DetectLangFrom(GetUserDefaultUILanguage(), locale);
    }();
    return lang;
}

struct UiStrings {
    const wchar_t* windowInstall;
    const wchar_t* windowUninstall;
    const wchar_t* pickFolderTitle;
    const wchar_t* headingReinstall;
    const wchar_t* headingUpdate;
    const wchar_t* headingInstall;
    const wchar_t* descUpdate;
    const wchar_t* descInstall;
    const wchar_t* labelFolder;
    const wchar_t* btnChange;
    const wchar_t* checkPublic;
    const wchar_t* checkOpenWhenDone;
    const wchar_t* warnClosingApps;
    const wchar_t* btnCancel;
    const wchar_t* btnUpdate;
    const wchar_t* btnInstall;
    const wchar_t* headingRemove;
    const wchar_t* descRemove;
    const wchar_t* warnDeleteSettings;
    const wchar_t* checkKeepSettings;
    const wchar_t* btnRemove;
    const wchar_t* headingUpdating;
    const wchar_t* headingInstalling;
    const wchar_t* headingRemoving;
    const wchar_t* stepStarting;
    const wchar_t* headingUpdated;
    const wchar_t* headingInstalled;
    const wchar_t* descInstalled;
    const wchar_t* linkGetQuest;
    const wchar_t* headingRemoved;
    const wchar_t* descRemovedKept;
    const wchar_t* descRemovedAudioWarn;
    const wchar_t* descRemovedDeleted;
    const wchar_t* btnClose;
    const wchar_t* btnOpenStreamer;
    const wchar_t* headingPartial;
    const wchar_t* headingInstallFailed;
    const wchar_t* headingRemoveFailed;
    const wchar_t* errUnknown;
    const wchar_t* labelIssues;
    const wchar_t* linkShowDetails;
    const wchar_t* msgAdminRequired;
    const wchar_t* msgMissingPayload;
    // C++-generated user-facing lines. Everything shown on the Failed page must come from here
    // or from the scripts; a hardcoded English literal on a zh/ja system reads as a bug report.
    const wchar_t* msgUnpackStep;
    const wchar_t* msgStagingFailed;
    const wchar_t* msgDamagedSetup;
    const wchar_t* msgInvalidDir;
    const wchar_t* msgUninstMissing;     // {path}
    const wchar_t* msgUninstUntrusted;   // {path}
    const wchar_t* msgPipeFail;
    const wchar_t* msgPsFail;
    const wchar_t* msgPartial;
    const wchar_t* msgStopped;           // {code}
    const wchar_t* msgTimeout;
};

const UiStrings& StringsFor(Lang lang) {
    static constexpr UiStrings kEn{
        L"RinCast Setup",
        L"Uninstall RinCast",
        L"Install RinCast in",
        L"Reinstall RinCast",
        L"Update RinCast",
        L"Install RinCast",
        L"RinCast {old} is installed. This puts {new} in its place and keeps your settings and paired headsets.",
        L"RinCast Streamer and its SteamVR driver. Then open RinCast on your headset to play this PC's games and use its desktop.",
        L"Folder",
        L"Change",
        L"Allow headsets on Public networks\nOnly where you trust the network. You can change it in RinCast Streamer.",
        L"Open RinCast Streamer when it's done",
        L"RinCast Streamer and SteamVR close while this runs.",
        L"Cancel",
        L"Update",
        L"Install",
        L"Remove RinCast",
        L"This removes RinCast Streamer, its SteamVR driver, its firewall rules and its shortcuts. RinCast on your headset stays.",
        L"If \"Keep my settings\" is unchecked, %LOCALAPPDATA%\\RinCast (including settings.json and your PC ID) will also be deleted.",
        L"Keep my settings\nKeep %LOCALAPPDATA%\\RinCast (settings.json, PC ID, and paired headsets) for reinstalling later.",
        L"Remove",
        L"Updating RinCast",
        L"Installing RinCast",
        L"Removing RinCast",
        L"Starting",
        L"RinCast is updated",
        L"RinCast is installed",
        L"Open RinCast on your headset and choose this PC. The first time, allow the headset here on the PC.",
        L"Get RinCast for the headset",
        L"RinCast was removed",
        L"Your settings in %LOCALAPPDATA%\\RinCast stay, for installing again later.",
        L"%LOCALAPPDATA%\\RinCast stays because the default audio devices could not be restored. replaced-audio-defaults.txt in it is what you need to undo that by hand.",
        L"%LOCALAPPDATA%\\RinCast (settings.json and PC ID) was removed too.",
        L"Close",
        L"Open RinCast Streamer",
        L"RinCast installed with issues",
        L"RinCast wasn't installed",
        L"RinCast wasn't removed",
        L"Something went wrong.",
        L"Issues ({n}):",
        L"Show the details",
        L"Administrator permission is required to install or remove RinCast.",
        L"This is RinCast's setup program without RinCast in it. Download RinCast-Setup.exe again.",
        L"Unpacking",
        L"Could not create a secure temporary setup folder.",
        L"This setup file is damaged. Download it again.",
        L"Invalid install directory path.",
        L"RinCast's uninstaller is missing from {path}.",
        L"The install folder is writable by normal users, so the elevated uninstaller was not run from it: {path}.",
        L"Could not create output pipe.",
        L"PowerShell didn't start.",
        L"RinCast was installed, but one or more setup steps failed. See details below.",
        L"The operation stopped (code {code}).",
        L"A setup step did not finish within 20 minutes and was stopped. Close other installers or antivirus prompts, then try again.",
    };
    static constexpr UiStrings kZhCN{
        L"RinCast 安装程序",
        L"卸载 RinCast",
        L"选择 RinCast 安装文件夹",
        L"重装 RinCast",
        L"更新 RinCast",
        L"安装 RinCast",
        L"已安装 RinCast {old}，将更新为 {new}，你的设置和已配对头显都会保留。",
        L"将安装 RinCast Streamer 及 SteamVR 驱动。安装完成后，在头显中打开 RinCast 即可游玩此电脑的游戏并使用桌面。",
        L"文件夹",
        L"更改",
        L"允许公用网络上的头显连接\n仅在信任的网络中开启，之后也可在 RinCast Streamer 中修改。",
        L"完成后打开 RinCast Streamer",
        L"运行期间将关闭 RinCast Streamer 和 SteamVR。",
        L"取消",
        L"更新",
        L"安装",
        L"移除 RinCast",
        L"将移除 RinCast Streamer、SteamVR 驱动、防火墙规则及快捷方式。头显上的 RinCast 不会被删除。",
        L"如果取消勾选“保留我的设置”，%LOCALAPPDATA%\\RinCast（包含 settings.json 和电脑 ID）也会被一并删除。",
        L"保留我的设置\n保留 %LOCALAPPDATA%\\RinCast（settings.json、电脑 ID 和已配对头显），方便日后重装。",
        L"移除",
        L"正在更新 RinCast",
        L"正在安装 RinCast",
        L"正在移除 RinCast",
        L"正在启动",
        L"RinCast 已更新",
        L"RinCast 已安装",
        L"在头显上打开 RinCast 并选择此电脑。首次连接时，请在电脑端允许该头显连接。",
        L"获取头显版 RinCast",
        L"RinCast 已移除",
        L"你的设置已保留在 %LOCALAPPDATA%\\RinCast 中，方便日后重新安装。",
        L"由于未能自动恢复默认音频设备，%LOCALAPPDATA%\\RinCast 已保留，可使用其中的 replaced-audio-defaults.txt 手动还原。",
        L"%LOCALAPPDATA%\\RinCast（settings.json 和电脑 ID）也已一并移除。",
        L"关闭",
        L"打开 RinCast Streamer",
        L"RinCast 已安装，但存在问题",
        L"RinCast 未能安装",
        L"RinCast 未能移除",
        L"发生未知错误。",
        L"问题（{n}）：",
        L"查看详细信息",
        L"安装或移除 RinCast 需要管理员权限。",
        L"此安装程序不包含 RinCast 安装包，请重新下载 RinCast-Setup.exe。",
        L"正在解包",
        L"无法创建安全的临时安装文件夹。",
        L"此安装程序已损坏，请重新下载。",
        L"安装目录路径无效。",
        L"{path} 中缺少 RinCast 的卸载程序。",
        L"安装文件夹允许普通用户写入，出于安全未在该目录运行提权卸载：{path}。",
        L"无法创建输出管道。",
        L"PowerShell 未能启动。",
        L"RinCast 已安装，但部分步骤失败，请查看下方详情。",
        L"操作已中止（代码 {code}）。",
        L"某个安装步骤超过 20 分钟未完成，已被停止。请关闭其他安装程序或安全软件的提示窗口后重试。",
    };
    static constexpr UiStrings kZhTW{
        L"RinCast 安裝程式",
        L"解除安裝 RinCast",
        L"選擇 RinCast 安裝資料夾",
        L"重新安裝 RinCast",
        L"更新 RinCast",
        L"安裝 RinCast",
        L"已安裝 RinCast {old}，將更新為 {new}，你的設定和已配對的頭戴裝置都會保留。",
        L"將安裝 RinCast Streamer 與 SteamVR 驅動程式。完成後，在頭戴裝置上開啟 RinCast，即可遊玩這台電腦的遊戲並使用桌面。",
        L"資料夾",
        L"變更",
        L"允許公用網路上的頭戴裝置連線\n僅在信任的網路中開啟，之後也可在 RinCast Streamer 中修改。",
        L"完成後開啟 RinCast Streamer",
        L"執行期間將會關閉 RinCast Streamer 和 SteamVR。",
        L"取消",
        L"更新",
        L"安裝",
        L"移除 RinCast",
        L"將移除 RinCast Streamer、SteamVR 驅動程式、防火牆規則及捷徑。頭戴裝置上的 RinCast 不會被刪除。",
        L"若取消勾選「保留我的設定」，%LOCALAPPDATA%\\RinCast（包含 settings.json 和電腦 ID）也會一併刪除。",
        L"保留我的設定\n保留 %LOCALAPPDATA%\\RinCast（settings.json、電腦 ID 與已配對的頭戴裝置），方便日後重新安裝。",
        L"移除",
        L"正在更新 RinCast",
        L"正在安裝 RinCast",
        L"正在移除 RinCast",
        L"正在啟動",
        L"RinCast 已更新",
        L"RinCast 已安裝",
        L"在頭戴裝置上開啟 RinCast 並選擇這台電腦。首次連線時，請在這台電腦上允許該頭戴裝置連線。",
        L"取得頭戴裝置版 RinCast",
        L"RinCast 已移除",
        L"你的設定已保留在 %LOCALAPPDATA%\\RinCast 中，方便日後重新安裝。",
        L"由於未能自動還原預設音訊裝置，%LOCALAPPDATA%\\RinCast 已保留，可使用其中的 replaced-audio-defaults.txt 手動還原。",
        L"%LOCALAPPDATA%\\RinCast（settings.json 和電腦 ID）也已一併移除。",
        L"關閉",
        L"開啟 RinCast Streamer",
        L"RinCast 已安裝，但有部分問題",
        L"RinCast 安裝失敗",
        L"RinCast 移除失敗",
        L"發生未知錯誤。",
        L"問題（{n}）：",
        L"檢視詳細資訊",
        L"安裝或移除 RinCast 需要系統管理員權限。",
        L"此安裝程式缺少 RinCast 安裝檔，請重新下載 RinCast-Setup.exe。",
        L"正在解壓縮",
        L"無法建立安全的暫存安裝資料夾。",
        L"此安裝檔案已損毀，請重新下載。",
        L"安裝路徑無效。",
        L"{path} 缺少 RinCast 的解除安裝程式。",
        L"安裝資料夾允許一般使用者寫入，基於安全未在此目錄執行提權解除安裝：{path}。",
        L"無法建立輸出管道。",
        L"PowerShell 未能啟動。",
        L"RinCast 已安裝，但部分步驟失敗，請檢視下方詳細資訊。",
        L"操作已中止（代碼 {code}）。",
        L"某個安裝步驟超過 20 分鐘未完成，已停止執行。請關閉其他安裝程式或防毒軟體的提示視窗後重試。",
    };
    static constexpr UiStrings kDe{
        L"RinCast-Setup",
        L"RinCast deinstallieren",
        L"Installationsordner für RinCast wählen",
        L"RinCast neu installieren",
        L"RinCast aktualisieren",
        L"RinCast installieren",
        L"RinCast {old} ist installiert. Es wird durch {new} ersetzt; deine Einstellungen und gekoppelten Headsets bleiben erhalten.",
        L"Installiert RinCast Streamer und den SteamVR-Treiber. Öffne danach RinCast auf deinem Headset, um Spiele dieses PCs zu spielen und seinen Desktop zu nutzen.",
        L"Ordner",
        L"Ändern",
        L"Headsets in öffentlichen Netzwerken erlauben\nNur in vertrauenswürdigen Netzwerken aktivieren. Lässt sich später in RinCast Streamer ändern.",
        L"RinCast Streamer nach Abschluss öffnen",
        L"RinCast Streamer und SteamVR werden währenddessen geschlossen.",
        L"Abbrechen",
        L"Aktualisieren",
        L"Installieren",
        L"RinCast entfernen",
        L"Entfernt RinCast Streamer, den SteamVR-Treiber, die Firewall-Regeln und Verknüpfungen. RinCast auf deinem Headset bleibt erhalten.",
        L"Wenn „Meine Einstellungen behalten“ deaktiviert ist, wird %LOCALAPPDATA%\\RinCast (einschließlich settings.json und deiner PC-ID) ebenfalls gelöscht.",
        L"Meine Einstellungen behalten\nBehält %LOCALAPPDATA%\\RinCast (settings.json, PC-ID und gekoppelte Headsets) für eine spätere Neuinstallation.",
        L"Entfernen",
        L"RinCast wird aktualisiert",
        L"RinCast wird installiert",
        L"RinCast wird entfernt",
        L"Wird gestartet",
        L"RinCast wurde aktualisiert",
        L"RinCast wurde installiert",
        L"Öffne RinCast auf deinem Headset und wähle diesen PC aus. Beim ersten Mal musst du das Headset hier am PC erlauben.",
        L"RinCast für das Headset holen",
        L"RinCast wurde entfernt",
        L"Deine Einstellungen in %LOCALAPPDATA%\\RinCast bleiben für eine spätere Neuinstallation erhalten.",
        L"%LOCALAPPDATA%\\RinCast bleibt erhalten, weil die Standard-Audiogeräte nicht wiederhergestellt werden konnten. Mit replaced-audio-defaults.txt darin kannst du das manuell rückgängig machen.",
        L"%LOCALAPPDATA%\\RinCast (settings.json und PC-ID) wurde ebenfalls entfernt.",
        L"Schließen",
        L"RinCast Streamer öffnen",
        L"RinCast mit Problemen installiert",
        L"RinCast konnte nicht installiert werden",
        L"RinCast konnte nicht entfernt werden",
        L"Etwas ist schiefgelaufen.",
        L"Probleme ({n}):",
        L"Details anzeigen",
        L"Zum Installieren oder Entfernen von RinCast sind Administratorrechte erforderlich.",
        L"Dieses Setup-Programm enthält kein RinCast-Paket. Lade RinCast-Setup.exe erneut herunter.",
        L"Dateien werden entpackt",
        L"Konnte keinen sicheren temporären Setup-Ordner erstellen.",
        L"Diese Setup-Datei ist beschädigt. Lade sie erneut herunter.",
        L"Ungültiger Installationspfad.",
        L"Der Uninstaller von RinCast fehlt in {path}.",
        L"Der Installationsordner ist für normale Benutzer schreibbar; der erhöhte Deinstallationsvorgang wurde daraus nicht gestartet: {path}.",
        L"Konnte die Ausgabepipe nicht erstellen.",
        L"PowerShell wurde nicht gestartet.",
        L"RinCast wurde installiert, aber einer oder mehrere Schritte sind fehlgeschlagen. Siehe Details unten.",
        L"Der Vorgang wurde beendet (Code {code}).",
        L"Ein Installationsschritt hat nach 20 Minuten nicht geendet und wurde gestoppt. Schließe andere Installer und Antivirus-Dialoge und versuche es erneut.",
    };
    static constexpr UiStrings kEs{
        L"Instalador de RinCast",
        L"Desinstalar RinCast",
        L"Elegir carpeta de instalación de RinCast",
        L"Reinstalar RinCast",
        L"Actualizar RinCast",
        L"Instalar RinCast",
        L"RinCast {old} está instalado. Se actualizará a {new} conservando tus ajustes y cascos emparejados.",
        L"Instala RinCast Streamer y su controlador de SteamVR. Luego abre RinCast en tu casco para jugar a los juegos de este PC y usar su escritorio.",
        L"Carpeta",
        L"Cambiar",
        L"Permitir cascos en redes públicas\nSolo en redes de confianza. Puedes cambiarlo después en RinCast Streamer.",
        L"Abrir RinCast Streamer al terminar",
        L"RinCast Streamer y SteamVR se cerrarán durante el proceso.",
        L"Cancelar",
        L"Actualizar",
        L"Instalar",
        L"Quitar RinCast",
        L"Elimina RinCast Streamer, su controlador de SteamVR, las reglas del firewall y los accesos directos. RinCast en tu casco no se borra.",
        L"Si desmarcas «Conservar mis ajustes», también se eliminará %LOCALAPPDATA%\\RinCast (incluidos settings.json y el ID de tu PC).",
        L"Conservar mis ajustes\nMantiene %LOCALAPPDATA%\\RinCast (settings.json, ID del PC y cascos emparejados) para reinstalarlo más adelante.",
        L"Quitar",
        L"Actualizando RinCast",
        L"Instalando RinCast",
        L"Quitando RinCast",
        L"Iniciando",
        L"RinCast se ha actualizado",
        L"RinCast se ha instalado",
        L"Abre RinCast en tu casco y elige este PC. La primera vez, permite el casco aquí en el PC.",
        L"Obtener RinCast para el casco",
        L"RinCast se ha quitado",
        L"Tus ajustes en %LOCALAPPDATA%\\RinCast se conservan por si vuelves a instalarlo más adelante.",
        L"%LOCALAPPDATA%\\RinCast se conservó porque no se pudieron restaurar los dispositivos de audio predeterminados. Usa replaced-audio-defaults.txt para revertirlo manualmente.",
        L"%LOCALAPPDATA%\\RinCast (settings.json e ID del PC) también se eliminó.",
        L"Cerrar",
        L"Abrir RinCast Streamer",
        L"RinCast se instaló con problemas",
        L"No se pudo instalar RinCast",
        L"No se pudo quitar RinCast",
        L"Algo salió mal.",
        L"Problemas ({n}):",
        L"Mostrar detalles",
        L"Se necesitan permisos de administrador para instalar o quitar RinCast.",
        L"Este instalador no contiene los archivos de RinCast. Vuelve a descargar RinCast-Setup.exe.",
        L"Desempaquetando archivos",
        L"No se pudo crear una carpeta temporal segura para la instalación.",
        L"Este archivo de instalación está dañado. Descárgalo de nuevo.",
        L"La ruta de instalación no es válida.",
        L"Falta el desinstalador de RinCast en {path}.",
        L"La carpeta de instalación permite escribir a usuarios normales; el desinstalador elevado no se ejecutó desde ella: {path}.",
        L"No se pudo crear la tubería de salida.",
        L"PowerShell no se inició.",
        L"RinCast se instaló, pero uno o más pasos fallaron. Consulta los detalles abajo.",
        L"La operación se detuvo (código {code}).",
        L"Un paso de la instalación no terminó en 20 minutos y se detuvo. Cierra otros instaladores o avisos del antivirus e inténtalo de nuevo.",
    };
    static constexpr UiStrings kFr{
        L"Installation de RinCast",
        L"Désinstaller RinCast",
        L"Choisir le dossier d'installation de RinCast",
        L"Réinstaller RinCast",
        L"Mettre à jour RinCast",
        L"Installer RinCast",
        L"RinCast {old} est installé. Il sera remplacé par {new} tout en conservant vos paramètres et casques associés.",
        L"Installe RinCast Streamer et son pilote SteamVR. Ouvrez ensuite RinCast sur votre casque pour jouer aux jeux de ce PC et utiliser son bureau.",
        L"Dossier",
        L"Modifier",
        L"Autoriser les casques sur les réseaux publics\nUniquement sur un réseau de confiance. Modifiable ensuite dans RinCast Streamer.",
        L"Ouvrir RinCast Streamer à la fin",
        L"RinCast Streamer et SteamVR seront fermés pendant l'opération.",
        L"Annuler",
        L"Mettre à jour",
        L"Installer",
        L"Retirer RinCast",
        L"Supprime RinCast Streamer, son pilote SteamVR, ses règles de pare-feu et ses raccourcis. RinCast reste installé sur votre casque.",
        L"Si « Conserver mes paramètres » est décoché, %LOCALAPPDATA%\\RinCast (y compris settings.json et l'identifiant du PC) sera aussi supprimé.",
        L"Conserver mes paramètres\nConserve %LOCALAPPDATA%\\RinCast (settings.json, identifiant du PC et casques associés) pour une réinstallation ultérieure.",
        L"Retirer",
        L"Mise à jour de RinCast",
        L"Installation de RinCast",
        L"Suppression de RinCast",
        L"Démarrage",
        L"RinCast est à jour",
        L"RinCast est installé",
        L"Ouvrez RinCast sur votre casque et choisissez ce PC. La première fois, autorisez le casque ici sur le PC.",
        L"Obtenir RinCast pour le casque",
        L"RinCast a été retiré",
        L"Vos paramètres dans %LOCALAPPDATA%\\RinCast sont conservés pour une réinstallation ultérieure.",
        L"%LOCALAPPDATA%\\RinCast a été conservé car les périphériques audio par défaut n'ont pas pu être restaurés. Utilisez replaced-audio-defaults.txt pour les rétablir manuellement.",
        L"%LOCALAPPDATA%\\RinCast (settings.json et identifiant du PC) a également été supprimé.",
        L"Fermer",
        L"Ouvrir RinCast Streamer",
        L"RinCast installé avec des problèmes",
        L"Échec de l'installation de RinCast",
        L"Échec de la suppression de RinCast",
        L"Une erreur s'est produite.",
        L"Problèmes ({n}) :",
        L"Afficher les détails",
        L"Les droits d'administrateur sont requis pour installer ou retirer RinCast.",
        L"Ce programme d'installation ne contient pas RinCast. Téléchargez à nouveau RinCast-Setup.exe.",
        L"Décompression des fichiers",
        L"Impossible de créer un dossier temporaire d'installation sécurisé.",
        L"Ce fichier d'installation est endommagé. Téléchargez-le à nouveau.",
        L"Chemin d'installation invalide.",
        L"Le désinstallateur de RinCast est absent de {path}.",
        L"Le dossier d'installation est accessible en écriture aux utilisateurs normaux ; le désinstallateur élevé n'a pas été exécuté depuis ce dossier : {path}.",
        L"Impossible de créer le tube de sortie.",
        L"PowerShell ne s'est pas lancé.",
        L"RinCast est installé, mais une ou plusieurs étapes ont échoué. Voir les détails ci-dessous.",
        L"L'opération s'est arrêtée (code {code}).",
        L"Une étape d'installation a dépassé 20 minutes et a été interrompue. Fermez les autres installateurs et les invites antivirus, puis réessayez.",
    };
    static constexpr UiStrings kJa{
        L"RinCast セットアップ",
        L"RinCast のアンインストール",
        L"RinCast のインストール先フォルダーを選択",
        L"RinCast を再インストール",
        L"RinCast を更新",
        L"RinCast をインストール",
        L"RinCast {old} がインストールされています。設定とペアリング済みヘッドセットを保持したまま {new} に更新します。",
        L"RinCast Streamer と SteamVR ドライバーをインストールします。完了後、ヘッドセットで RinCast を開くとこの PC のゲームやデスクトップを利用できます。",
        L"フォルダー",
        L"変更",
        L"パブリック ネットワークのヘッドセットを許可\n信頼できるネットワークでのみ有効にしてください。後から RinCast Streamer で変更できます。",
        L"完了後に RinCast Streamer を開く",
        L"実行中は RinCast Streamer と SteamVR が終了します。",
        L"キャンセル",
        L"更新",
        L"インストール",
        L"RinCast を削除",
        L"RinCast Streamer、SteamVR ドライバー、ファイアウォール規則、ショートカットを削除します。ヘッドセット上の RinCast は削除されません。",
        L"「設定を保持する」のチェックを外すと、%LOCALAPPDATA%\\RinCast（settings.json と PC ID を含む）も削除されます。",
        L"設定を保持する\n後で再インストールできるよう、%LOCALAPPDATA%\\RinCast（settings.json、PC ID、ペアリング済みヘッドセット）を残します。",
        L"削除",
        L"RinCast を更新中",
        L"RinCast をインストール中",
        L"RinCast を削除中",
        L"開始しています",
        L"RinCast を更新しました",
        L"RinCast をインストールしました",
        L"ヘッドセットで RinCast を開き、この PC を選択してください。初回接続時はこの PC 側でヘッドセットを許可します。",
        L"ヘッドセット版 RinCast を入手",
        L"RinCast を削除しました",
        L"設定は %LOCALAPPDATA%\\RinCast に残っています。後で再インストールできます。",
        L"既定のオーディオ デバイスを復元できなかったため、%LOCALAPPDATA%\\RinCast を残しています。中の replaced-audio-defaults.txt を使って手動で元に戻せます。",
        L"%LOCALAPPDATA%\\RinCast（settings.json と PC ID）も削除しました。",
        L"閉じる",
        L"RinCast Streamer を開く",
        L"RinCast はインストールされましたが、問題があります",
        L"RinCast をインストールできませんでした",
        L"RinCast を削除できませんでした",
        L"エラーが発生しました。",
        L"問題（{n} 件）:",
        L"詳細を表示",
        L"RinCast のインストールまたは削除には管理者権限が必要です。",
        L"このセットアップには RinCast 本体が含まれていません。RinCast-Setup.exe をもう一度ダウンロードしてください。",
        L"ファイルを展開しています",
        L"安全な一時セットアップ フォルダーを作成できませんでした。",
        L"このセットアップ ファイルは破損しています。もう一度ダウンロードしてください。",
        L"インストール先のパスが無効です。",
        L"{path} に RinCast のアンインストーラーがありません。",
        L"インストールフォルダーは一般ユーザーが書き込みできるため、昇格したアンインストールは実行されませんでした: {path}。",
        L"出力パイプを作成できませんでした。",
        L"PowerShell を起動できませんでした。",
        L"RinCast はインストールされましたが、一部のステップが失敗しました。詳細は以下を確認してください。",
        L"操作が中止されました (コード {code})。",
        L"あるインストール ステップが 20 分以内に完了しなかったため停止しました。他のインストーラーやセキュリティソフトのダイアログを閉じて再試行してください。",
    };
    switch (lang) {
        case Lang::ZhCN: return kZhCN;
        case Lang::ZhTW: return kZhTW;
        case Lang::De: return kDe;
        case Lang::Es: return kEs;
        case Lang::Fr: return kFr;
        case Lang::Ja: return kJa;
        case Lang::En:
        default: return kEn;
    }
}

const UiStrings& S() { return StringsFor(CurrentLang()); }

std::wstring ReplaceAll(std::wstring text, std::wstring_view token, std::wstring_view replacement) {
    if (token.empty()) return text;
    size_t pos = 0;
    while ((pos = text.find(token, pos)) != std::wstring::npos) {
        text.replace(pos, token.size(), replacement);
        pos += replacement.size();
    }
    return text;
}

std::wstring FormatUpdateDesc(const UiStrings& s, const std::wstring& oldVer, const std::wstring& newVer) {
    return ReplaceAll(ReplaceAll(s.descUpdate, L"{old}", oldVer), L"{new}", newVer);
}

std::wstring FormatIssuesLabel(const UiStrings& s, size_t count) {
    return ReplaceAll(s.labelIssues, L"{n}", std::to_wstring(count));
}

std::wstring SelfPath() {
    wchar_t p[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, p, MAX_PATH * 4);
    return p;
}

std::wstring RegStringIn(HKEY root, const wchar_t* name) {
    wchar_t buf[1024];
    DWORD size = sizeof(buf);
    if (RegGetValueW(root, kUninstallKey, name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
    return buf;
}

std::wstring RegString(const wchar_t* name) {
    // Prefer HKLM (system-wide admin install) before falling back to legacy HKCU per-user install.
    std::wstring v = RegStringIn(HKEY_LOCAL_MACHINE, name);
    if (!v.empty()) return v;
    return RegStringIn(HKEY_CURRENT_USER, name);
}

bool IsAllowedAdminSid(PSID sid, bool allowCreatorOwner) {
    if (!sid || !IsValidSid(sid)) return false;
    LPWSTR str = nullptr;
    if (!ConvertSidToStringSidW(sid, &str) || !str) return false;
    const bool ok = _wcsicmp(str, L"S-1-5-18") == 0 || _wcsicmp(str, L"S-1-5-32-544") == 0 ||
                    _wcsicmp(str, L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464") == 0 ||
                    (allowCreatorOwner && _wcsicmp(str, L"S-1-3-0") == 0);
    LocalFree(str);
    return ok;
}

// Owner + DACL judgment for one object: owner must be an allowed admin SID, the DACL must be
// non-empty, and every non-allowed principal must hold no write/delete/ACL-mutation bit.
// Shared by the path-based walk (IsAdminOnlyPathAcl) and the handle-based check (IsAdminOnlyHandleAcl).
bool IsAdminOnlyDacl(PSID owner, PACL dacl, DWORD writeMask) {
    if (!IsAllowedAdminSid(owner, false) || !dacl) return false;
    ACL_SIZE_INFORMATION asi{};
    if (!GetAclInformation(dacl, &asi, sizeof(asi), AclSizeInformation)) return false;
    for (DWORD i = 0; i < asi.AceCount; ++i) {
        LPVOID rawAce = nullptr;
        if (!GetAce(dacl, i, &rawAce) || !rawAce) return false;
        const auto* hdr = static_cast<const ACE_HEADER*>(rawAce);
        if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
        if (hdr->AceFlags & INHERIT_ONLY_ACE) continue;
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
        PSID sid = reinterpret_cast<PSID>(const_cast<DWORD*>(&ace->SidStart));
        if (IsAllowedAdminSid(sid, true)) continue;
        if (ace->Mask & writeMask) return false;
    }
    return true;
}

bool IsAdminOnlyPathAcl(const fs::path& path) {
    const std::wstring raw = path.wstring();
    if (raw.empty() || raw.rfind(L"\\\\", 0) == 0) return false;
    std::error_code ec;
    fs::path cur = fs::absolute(path, ec);
    if (ec || cur.empty()) return false;
    const std::wstring curStr = cur.wstring();
    const bool isDriveLetter = !curStr.empty() &&
                               ((curStr[0] >= L'A' && curStr[0] <= L'Z') || (curStr[0] >= L'a' && curStr[0] <= L'z'));
    if (curStr.size() < 3 || curStr.rfind(L"\\\\", 0) == 0 || !isDriveLetter || curStr[1] != L':' || curStr[2] != L'\\') {
        return false;
    }
    const fs::path root = cur.root_path();
    while (!cur.empty()) {
        const DWORD attrs = GetFileAttributesW(cur.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        PSID owner = nullptr;
        PACL dacl = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (GetNamedSecurityInfoW(cur.c_str(), SE_FILE_OBJECT,
                                  OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl,
                                  nullptr, &sd) != ERROR_SUCCESS) {
            return false;
        }
        const bool isRoot = (_wcsicmp(cur.c_str(), root.c_str()) == 0);
        const DWORD writeMask = isRoot ? 0x500D0042u : 0x500D0156u;
        const bool ok = IsAdminOnlyDacl(owner, dacl, writeMask);
        if (sd) LocalFree(sd);
        if (!ok) return false;
        if (_wcsicmp(cur.c_str(), root.c_str()) == 0) break;
        const fs::path parent = cur.parent_path();
        if (parent == cur) break;
        cur = parent;
    }
    return true;
}

// Single-node check on an already-opened, verified non-reparse handle (no parent walk): used where
// the object sits under a standard folder that itself grants Users write bits (e.g. ProgramData),
// so a path-based walk to the drive root would false-negative on the inherited parent ACEs.
bool IsAdminOnlyHandleAcl(HANDLE h) {
    if (h == INVALID_HANDLE_VALUE) return false;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                         &owner, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS) {
        return false;
    }
    const bool ok = IsAdminOnlyDacl(owner, dacl, 0x500D0156u);
    if (sd) LocalFree(sd);
    return ok;
}

bool ProcessRunning(const wchar_t* exe) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    bool found = false;
    for (BOOL more = Process32FirstW(snap, &pe); more && !found; more = Process32NextW(snap, &pe))
        found = _wcsicmp(pe.szExeFile, exe) == 0;
    CloseHandle(snap);
    return found;
}

// Open links and the streamer through the shell.
void OpenAsUser(const std::wstring& target) {
    ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"\"" + target + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

bool IsServiceRunning(const wchar_t* serviceName) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, serviceName, SERVICE_QUERY_STATUS);
    bool running = false;
    if (svc) {
        SERVICE_STATUS_PROCESS ssp{};
        DWORD bytesNeeded = 0;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp),
                                 &bytesNeeded)) {
            running = (ssp.dwCurrentState == SERVICE_RUNNING);
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return running;
}

void OpenOrWakeStreamerSync(const std::wstring& exePath) {
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    constexpr wchar_t kStreamerWindowClass[] = L"RinCastStreamerWindow";
    constexpr UINT WM_STREAMER_SHOW = WM_APP + 3;
    bool woken = false;
    if (IsServiceRunning(L"RinCastService")) {
        for (int i = 0; i < 25; ++i) {
            if (HWND existing = FindWindowW(kStreamerWindowClass, nullptr)) {
                PostMessageW(existing, WM_STREAMER_SHOW, 0, 0);
                woken = true;
                break;
            }
            Sleep(200);
        }
    }
    if (!woken) OpenAsUser(exePath);
    if (SUCCEEDED(hr)) CoUninitialize();
}

#ifndef RC_UNINSTALLER
// ---- the payload: files appended to this program ----------------------------------------
// [file]... then [u64 start][u32 count][magic]. Each file: u32 path length, UTF-8 path with
// '/', u64 size, bytes.

bool Pack(const fs::path& dir, const fs::path& out) {
    std::ifstream self(SelfPath(), std::ios::binary);
    std::ofstream o(out, std::ios::binary | std::ios::trunc);
    if (!self || !o) return false;
    o << self.rdbuf();
    const uint64_t start = uint64_t(o.tellp());
    uint32_t count = 0;
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        std::string rel = Narrow(fs::relative(e.path(), dir).wstring());
        std::replace(rel.begin(), rel.end(), '\\', '/');
        std::ifstream in(e.path(), std::ios::binary);
        if (!in) return false;
        const uint64_t size = uint64_t(e.file_size());
        const uint32_t len = uint32_t(rel.size());
        o.write(reinterpret_cast<const char*>(&len), 4);
        o.write(rel.data(), len);
        o.write(reinterpret_cast<const char*>(&size), 8);
        if (size > 0) o << in.rdbuf();
        if (!o) return false;
        count++;
    }
    o.write(reinterpret_cast<const char*>(&start), 8);
    o.write(reinterpret_cast<const char*>(&count), 4);
    o.write(kMagic, 8);
    return bool(o);
}

bool HasPayload() {
    std::ifstream f(SelfPath(), std::ios::binary);
    char magic[8] = {};
    f.seekg(-8, std::ios::end);
    f.read(magic, 8);
    return f && std::equal(magic, magic + 8, kMagic);
}

bool IsSafeRelativePayloadPath(const std::string& rel) {
    if (rel.empty() || rel.size() > 4096) return false;
    if (rel.front() == '/' || rel.front() == '\\') return false;
    for (unsigned char c : rel) {
        if (c == '\0' || c == '\\' || c == ':') return false;
        if (c < 0x20) return false;
    }
    const fs::path p = fs::path(Widen(rel));
    if (p.has_root_path() || p.has_root_name()) return false;
    for (const auto& part : p) {
        if (part == L".." || part == L".") return false;
    }
    return true;
}

bool Extract(const fs::path& to) {
    std::ifstream f(SelfPath(), std::ios::binary | std::ios::ate);
    const std::streamoff totalSize = f.tellg();
    if (!f || totalSize < 20) return false;
    uint64_t start = 0;
    uint32_t count = 0;
    char magic[8] = {};
    f.seekg(totalSize - 20);
    f.read(reinterpret_cast<char*>(&start), 8);
    f.read(reinterpret_cast<char*>(&count), 4);
    f.read(magic, 8);
    const uint64_t payloadEnd = uint64_t(totalSize - 20);
    if (!f || !std::equal(magic, magic + 8, kMagic) || count > 4096 || start > payloadEnd) return false;

    struct EntryMeta {
        std::string rel;
        uint64_t offset = 0;
        uint64_t size = 0;
    };
    std::vector<EntryMeta> entries;
    entries.reserve(count);

    f.seekg(std::streamoff(start));
    uint64_t cursor = start;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t len = 0;
        uint64_t size = 0;
        f.read(reinterpret_cast<char*>(&len), 4);
        if (!f || len == 0 || len > 4096 || cursor + 4 > payloadEnd) return false;
        cursor += 4;
        if (uint64_t(len) > payloadEnd - cursor) return false;
        std::string rel(len, '\0');
        f.read(rel.data(), len);
        cursor += uint64_t(len);
        if (!f || cursor + 8 > payloadEnd) return false;
        f.read(reinterpret_cast<char*>(&size), 8);
        cursor += 8;
        if (!f || !IsSafeRelativePayloadPath(rel)) return false;
        if (size > payloadEnd - cursor) return false;
        entries.push_back(EntryMeta{std::move(rel), cursor, size});
        cursor += size;
        f.seekg(std::streamoff(cursor));
        if (!f) return false;
    }

    std::vector<char> buf(1 << 20);
    std::error_code ec;
    auto cleanupPartial = [&]() {
        std::error_code cec;
        fs::remove_all(to, cec);
    };

    for (const auto& entry : entries) {
        f.clear();
        f.seekg(std::streamoff(entry.offset));
        if (!f) { cleanupPartial(); return false; }
        const fs::path path = to / fs::path(Widen(entry.rel));
        fs::create_directories(path.parent_path(), ec);
        if (ec) { cleanupPartial(); return false; }
        std::ofstream o(path, std::ios::binary | std::ios::trunc);
        if (!o) { cleanupPartial(); return false; }
        for (uint64_t left = entry.size; left > 0;) {
            const size_t n = size_t(std::min<uint64_t>(left, buf.size()));
            f.read(buf.data(), std::streamsize(n));
            if (!f || f.gcount() != std::streamsize(n)) {
                o.close();
                cleanupPartial();
                return false;  // truncated payload
            }
            o.write(buf.data(), std::streamsize(n));
            if (!o) {
                o.close();
                cleanupPartial();
                return false;
            }
            left -= n;
        }
        o.flush();
        o.close();
        if (o.fail()) { cleanupPartial(); return false; }
    }
    return true;
}

#endif  // RC_UNINSTALLER

// ---- running the steps ------------------------------------------------------------------

struct Progress {
    std::function<void(const std::wstring&)> step;     // "Copying files to ..."
    std::function<void(const std::wstring&)> warning;  // worth showing at the end
};

std::wstring QuoteArg(const std::wstring& s);

// Runs a script hidden and reports its "-> " steps. Returns its exit code; `error` gets the
// line that says why it failed, and `log` everything.
// A 20-minute TerminateProcess skips install.ps1's trap, so the service can stay
// stopped and disabled. The script writes ProgramData\RinCast\install-service-state.txt
// before it stops the service; restore that state here.
bool RunSystemSc(const wchar_t* systemDir, const std::wstring& args, DWORD& exitCode) {
    exitCode = 1;
    const std::wstring scPath = std::wstring(systemDir) + L"\\sc.exe";
    const DWORD attrs = GetFileAttributesW(scPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    std::wstring cmd = QuoteArg(scPath) + L" " + args;
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(scPath.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, systemDir, &si, &pi)) {
        return false;
    }
    // R7 B-03: a hung sc.exe must not surface STILL_ACTIVE (259) as its exit code.
    if (WaitForSingleObject(pi.hProcess, 30000) == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
}

// Opens an existing directory or file without following a reparse point, and verifies by handle
// that the target is neither a reparse point nor the wrong object type. The handle is closed on
// every failure path; on success the caller owns it and must close it.
static HANDLE OpenNonReparseTarget(const fs::path& path, bool wantDir, DWORD access) {
    const DWORD shareMode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT | (wantDir ? FILE_FLAG_BACKUP_SEMANTICS : 0);
    HANDLE h = CreateFileW(path.c_str(), access, shareMode, nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (!GetFileInformationByHandle(h, &bhfi) || (bhfi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    const bool isDir = (bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (isDir != wantDir) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

void RestoreServiceAfterKilledInstall() {
    wchar_t programData[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"ProgramData", programData, MAX_PATH)) return;
    const fs::path stateDir = fs::path(programData) / L"RinCast";
    const fs::path state = stateDir / L"install-service-state.txt";
    // Verify the directory by handle first: a swapped junction/symlink between the check and the
    // restore must not redirect the cleanup into another folder.
    HANDLE dirHandle = OpenNonReparseTarget(stateDir, true, FILE_READ_ATTRIBUTES);
    if (dirHandle == INVALID_HANDLE_VALUE) return;
    if (!IsAdminOnlyHandleAcl(dirHandle)) {
        CloseHandle(dirHandle);
        return;
    }
    CloseHandle(dirHandle);
    // The state file is checked and read through the same handle, so nothing can be swapped in
    // between the ACL check and the read.
    HANDLE fileHandle = OpenNonReparseTarget(state, false, GENERIC_READ);
    if (fileHandle == INVALID_HANDLE_VALUE) return;
    if (!IsAdminOnlyHandleAcl(fileHandle)) {
        CloseHandle(fileHandle);
        return;
    }
    std::string body;
    char chunk[1024]{};
    DWORD got = 0;
    while (ReadFile(fileHandle, chunk, sizeof(chunk), &got, nullptr) && got > 0) body.append(chunk, got);
    CloseHandle(fileHandle);
    std::string serviceName = "RinCastService";
    std::string start, running, line;
    size_t pos = 0;
    while (pos < body.size()) {
        const size_t nl = body.find('\n', pos);
        line = (nl == std::string::npos) ? body.substr(pos) : body.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("service=", 0) == 0) serviceName = line.substr(8);
        if (line.rfind("start=", 0) == 0) start = line.substr(6);
        if (line.rfind("running=", 0) == 0) running = line.substr(8);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    const bool validService = (serviceName == "RinCastService");
    const bool validStart = (start == "auto" || start == "delayed-auto" || start == "demand" || start == "disabled");
    wchar_t systemDir[MAX_PATH]{};
    bool restoreOk = true;
    if (!GetSystemDirectoryW(systemDir, MAX_PATH)) {
        // R11 B9-01: without the system directory sc.exe cannot be run at all, so the
        // restore did not happen; keep the state file for the next attempt.
        restoreOk = false;
    } else if (validService) {
        DWORD scCode = 1;
        if (validStart) {
            const std::wstring wStart(start.begin(), start.end());
            if (!RunSystemSc(systemDir, L"config RinCastService start= " + wStart, scCode) || scCode != 0)
                restoreOk = false;
        }
        if (running == "1") {
            // 1056 = an instance of the service is already running: the desired end state
            // is met, so do not treat it as a restore failure.
            if (!RunSystemSc(systemDir, L"start RinCastService", scCode) || (scCode != 0 && scCode != 1056))
                restoreOk = false;
        }
    }
    // R8 B8-04: keep the state file when a restore command failed so the next install
    // attempt can retry; delete it once the service state is restored (or nothing to do).
    if (restoreOk) {
        std::error_code ec;
        fs::remove(state, ec);
    }
}

int RunScript(const fs::path& script, const std::wstring& args, const Progress& p, std::wstring& error, std::wstring& log) {
    wchar_t system[MAX_PATH];
    GetSystemDirectoryW(system, MAX_PATH);
    std::wstring cmd = QuoteArg(std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe") +
                       L" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + QuoteArg(script.wstring());
    if (!args.empty()) cmd += L" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        error = S().msgPipeFail;
        return -1;
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
            CloseHandle(job);
            job = nullptr;
        }
    }
    // R7 B-07: fail closed like the service launchers (pc/service/main.cpp) — without a
    // KILL_ON_JOB_CLOSE job the 20-minute watchdog cannot reach the script's children.
    if (!job) {
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        error = S().msgPsFail;
        return -1;
    }
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    // CREATE_SUSPENDED: bind the job before the script can spawn children, otherwise the
    // 20-minute watchdog cannot kill grandchildren (same discipline as pc/service/main.cpp).
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                        system, &si, &pi)) {
        if (job) CloseHandle(job);
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        error = S().msgPsFail;
        return -1;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        // R7 B-07: the script would run outside job containment; stop it and fail closed.
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        CloseHandle(job);
        CloseHandle(readPipe);
        CloseHandle(writePipe);
        error = S().msgPsFail;
        return -1;
    }
    ResumeThread(pi.hThread);
    CloseHandle(writePipe);
    std::string pending;
    char chunk[4096];
    DWORD got = 0;
    auto line = [&](std::string l) {
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        const std::wstring w = Widen(l);
        log += w + L"\r\n";
        if (l.rfind("-> ", 0) == 0) p.step(w.substr(3));
        else if (l.rfind("!  ", 0) == 0) p.warning(w.substr(3));
        else if (l.find("RinCast was not installed: ") != std::string::npos) {
            const size_t pos = w.find(L": ");
            error = pos != std::wstring::npos ? w.substr(pos + 2) : w;
        }
    };
    // Polling read, not a blocking ReadFile: a step stuck on a driver prompt or a hung firewall
    // call used to leave the Working page frozen forever (no output, no way out). The watchdog
    // caps the whole script so the user always lands on a page with an explanation.
    constexpr ULONGLONG kRunTimeoutMs = 20ull * 60ull * 1000ull;
    const ULONGLONG deadline = GetTickCount64() + kRunTimeoutMs;
    bool timedOut = false;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr)) break;  // every writer closed
        if (avail) {
            if (!ReadFile(readPipe, chunk, sizeof(chunk), &got, nullptr) || got == 0) break;
            pending.append(chunk, got);
            for (size_t nl; (nl = pending.find('\n')) != std::string::npos; pending.erase(0, nl + 1))
                line(pending.substr(0, nl));
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
            Sleep(50);  // the last bytes may still be in flight behind the exit notification
            DWORD rest = 0;
            if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &rest, nullptr) || rest == 0) break;
            continue;
        }
        if (GetTickCount64() >= deadline) {
            if (job) TerminateJobObject(job, 124);
            TerminateProcess(pi.hProcess, 124);
            timedOut = true;
            break;
        }
        Sleep(80);
    }
    if (!pending.empty()) line(pending);
    WaitForSingleObject(pi.hProcess, timedOut ? 10000 : INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (job) CloseHandle(job);
    CloseHandle(readPipe);
    if (timedOut) {
        if (error.empty()) error = S().msgTimeout;
        p.warning(S().msgTimeout);
        RestoreServiceAfterKilledInstall();
        return 124;
    }
    return int(code);
}

struct Options {
    std::wstring dir;
    bool allowPublic = false;
    bool keepSettings = false;
    bool allowPartial = false;
};

bool IsSafeInstallDirArg(const std::wstring& dir) {
    if (dir.empty()) return false;
    for (wchar_t c : dir) {
        if (c < 0x20 || c == L'"') return false;
    }
    return true;
}

std::wstring QuoteArg(const std::wstring& s) {
    std::wstring out = L"\"";
    size_t bs = 0;
    for (wchar_t c : s) {
        if (c == L'\\') {
            ++bs;
        } else if (c == L'"') {
            out.append(bs * 2 + 1, L'\\');
            out += L'"';
            bs = 0;
        } else {
            out.append(bs, L'\\');
            out += c;
            bs = 0;
        }
    }
    out.append(bs * 2, L'\\');
    out += L'"';
    return out;
}

bool CreateAdminStagingDir(const wchar_t* prefix, fs::path& outDir) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)",
                                                           SDDL_REVISION_1, &sd, nullptr)) {
        return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};

    fs::path root;
    const int kBaseCsidls[] = {CSIDL_PROGRAM_FILES_COMMON, CSIDL_PROGRAM_FILES};
    for (int csidl : kBaseCsidls) {
        wchar_t base[MAX_PATH]{};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, csidl, nullptr, 0, base)) && base[0]) {
            const fs::path candidateRoot = fs::path(base) / L"RinCastSetup";
            CreateDirectoryW(candidateRoot.c_str(), &sa);
            const DWORD rootAttrs = GetFileAttributesW(candidateRoot.c_str());
            if (rootAttrs != INVALID_FILE_ATTRIBUTES && (rootAttrs & FILE_ATTRIBUTE_DIRECTORY) &&
                !(rootAttrs & FILE_ATTRIBUTE_REPARSE_POINT) && IsAdminOnlyPathAcl(candidateRoot)) {
                root = candidateRoot;
                break;
            }
        }
    }
    if (root.empty()) {
        LocalFree(sd);
        return false;
    }

    const ULONGLONG tick = GetTickCount64();
    const DWORD pid = GetCurrentProcessId();
    for (int attempt = 0; attempt < 16; ++attempt) {
        const fs::path cand = root / (std::wstring(prefix) + std::to_wstring(pid) + L"-" + std::to_wstring(tick) +
                                      L"-" + std::to_wstring(attempt));
        if (CreateDirectoryW(cand.c_str(), &sa)) {
            const DWORD attrs = GetFileAttributesW(cand.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
                !(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
                LocalFree(sd);
                outDir = cand;
                return true;
            }
        }
    }
    LocalFree(sd);
    return false;
}

// Delete staging folders older than a day that earlier runs of this program left behind (a
// killed or crashed setup can't remove them itself). Only inside the RinCastSetup folder we
// created ourselves, only when its ACL is still admin-only, and only for our own name pattern;
// everything is best effort with error codes swallowed.
void SweepStaleStaging() {
    std::error_code ec;
    for (int csidl : {CSIDL_PROGRAM_FILES_COMMON, CSIDL_PROGRAM_FILES}) {
        wchar_t base[MAX_PATH]{};
        if (FAILED(SHGetFolderPathW(nullptr, csidl, nullptr, 0, base)) || !base[0]) continue;
        const fs::path root = fs::path(base) / L"RinCastSetup";
        if (!fs::exists(root, ec) || ec) continue;
        if (!IsAdminOnlyPathAcl(root)) continue;  // someone else owns it now; hands off
        for (const auto& e : fs::directory_iterator(root, ec)) {
            std::error_code eec;
            if (eec || !e.is_directory(eec) || eec) continue;
            const std::wstring name = e.path().filename().wstring();
            if (name.rfind(L"RinCast-Setup-", 0) != 0 && name.rfind(L"RinCast-Uninstall-", 0) != 0) continue;
            const auto mtime = fs::last_write_time(e.path(), eec);
            if (eec) continue;
            if (mtime > fs::file_time_type::clock::now() - std::chrono::hours(24)) continue;  // another run's fresh folder
            fs::remove_all(e.path(), eec);
        }
    }
}

#ifndef RC_UNINSTALLER
int Install(const Options& o, const Progress& p, std::wstring& error, std::wstring& log) {
    const UiStrings& ui = S();
    if (!IsSafeInstallDirArg(o.dir)) {
        error = ui.msgInvalidDir;
        return 1;
    }
    // Recover a service left stopped/disabled by a previously killed setup, before any install step.
    RestoreServiceAfterKilledInstall();
    fs::path work;
    if (!CreateAdminStagingDir(L"RinCast-Setup-", work)) {
        error = ui.msgStagingFailed;
        return 1;
    }
    SweepStaleStaging();  // crash leftovers from earlier runs of this same folder
    std::error_code ec;
    p.step(ui.msgUnpackStep);
    if (!Extract(work)) {
        fs::remove_all(work, ec);
        error = ui.msgDamagedSetup;
        return 1;
    }
    std::wstring args = L"-InstallDir " + QuoteArg(o.dir) + L" -NoStart";
    if (o.allowPublic) args += L" -AllowPublic";
    if (o.allowPartial) args += L" -AllowPartial";
    const int code = RunScript(work / L"install.ps1", args, p, error, log);
    fs::remove_all(work, ec);
    if (code != 0 && error.empty()) {
        if (code == 2) error = ui.msgPartial;
        else error = ReplaceAll(ui.msgStopped, L"{code}", std::to_wstring(code));
    }
    return code;
}

#endif  // RC_UNINSTALLER

int Uninstall(const Options& o, const Progress& p, std::wstring& error, std::wstring& log) {
    const UiStrings& ui = S();
    if (!IsSafeInstallDirArg(o.dir)) {
        error = ui.msgInvalidDir;
        return 1;
    }
    p.step(ui.headingRemoving);
    const fs::path dir(o.dir);
    const fs::path script = dir / L"uninstall.ps1";
    const fs::path sentinel = dir / L".rincast-install";
    std::error_code ec;
    if (!fs::exists(script, ec)) {
        error = ReplaceAll(ui.msgUninstMissing, L"{path}", o.dir);
        return 1;
    }
    if (!fs::exists(sentinel, ec) || !IsAdminOnlyPathAcl(dir) || !IsAdminOnlyPathAcl(script)) {
        error = ReplaceAll(ui.msgUninstUntrusted, L"{path}", o.dir);
        return 1;
    }
    SweepStaleStaging();
    const int code = RunScript(script, o.keepSettings ? L"-KeepSettings" : L"", p, error, log);
    if (code != 0 && error.empty()) error = ReplaceAll(ui.msgStopped, L"{code}", std::to_wstring(code));
    return code;
}

// What this program does: install, or for the uninstaller, remove.
int Work(const Options& o, const Progress& p, std::wstring& error, std::wstring& log) {
#ifdef RC_UNINSTALLER
    return Uninstall(o, p, error, log);
#else
    return Install(o, p, error, log);
#endif
}

// ---- the window ---------------------------------------------------------------------------

enum class Mode { Install, Uninstall };
enum class Page { Choose, Working, Done, Failed };

struct Rgb {
    BYTE r, g, b;
    COLORREF c() const { return RGB(r, g, b); }
};
// Aero Paper palette (matches pc/streamer/ui/app.css :root tokens).
const Rgb kBg{238, 243, 248}, kSurface{252, 254, 255}, kSurfaceSubtle{234, 241, 248}, kText{19, 32, 48},
    kMuted{72, 91, 112}, kAccent{11, 92, 196}, kAccentHover{9, 82, 181}, kAccentInk{252, 254, 255},
    kControl{228, 237, 246}, kControlHover{216, 229, 244}, kControlPress{200, 218, 240}, kEdge{115, 136, 160},
    kHoverRow{235, 242, 250}, kWarn{166, 82, 8}, kDanger{196, 43, 53}, kDangerHover{166, 32, 41}, kLine{216, 227, 239};

struct Item {
    enum Kind { Button, Check, Link } kind;
    RECT r;  // in device pixels
    std::wstring label;
    int style = 0;  // buttons: 0 secondary, 1 primary, 2 danger
    bool* value = nullptr;
    std::function<void()> run;
};

struct App {
    HWND hwnd = nullptr;
    Mode mode = Mode::Install;
    Page page = Page::Choose;
    Options options;
    bool openWhenDone = true;
    bool updating = false;
    std::wstring installedVersion, newVersion = Widen(RINCAST_VERSION_STRING);
    std::wstring step, error, log;
    std::vector<std::wstring> warnings;
    int steps = 0;
    int exitCode = 0;
    std::vector<Item> items;
    int hot = -1, pressed = -1;
    int focus = -1;  // keyboard caret into items; owner-drawn UI has no real focus, so we track it here
    UINT dpi = 96;
    HFONT title = nullptr, body = nullptr, note = nullptr, bold = nullptr;
    HICON brandIcon = nullptr;
    int brandIconSz = 0;
    std::thread worker;
    std::thread launcher;

    int S(int v) const { return MulDiv(v, int(dpi), 96); }
};

App g;
constexpr UINT WM_STEP = WM_APP + 1, WM_WARN = WM_APP + 2, WM_FINISHED = WM_APP + 3;

void DestroyBrandIcon() {
    if (g.brandIcon) {
        DestroyIcon(g.brandIcon);
        g.brandIcon = nullptr;
        g.brandIconSz = 0;
    }
}

HICON GetBrandIcon(int iconSz) {
    if (g.brandIcon && g.brandIconSz == iconSz) return g.brandIcon;
    DestroyBrandIcon();
    g.brandIcon = static_cast<HICON>(
        LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, iconSz, iconSz, LR_DEFAULTCOLOR));
    g.brandIconSz = g.brandIcon ? iconSz : 0;
    return g.brandIcon;
}

// GDI silently substitutes an unknown face name; ask what actually got picked. "Segoe UI
// Variable" only ships with Windows 11, so without this a Windows 10 user would see an
// arbitrary fallback for the whole window.
bool FaceExists(const wchar_t* face) {
    HDC dc = GetDC(nullptr);
    HFONT f = CreateFontW(12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, face);
    wchar_t name[LF_FACESIZE]{};
    bool exists = false;
    if (f) {
        auto old = SelectObject(dc, f);
        if (GetTextFaceW(dc, LF_FACESIZE, name)) exists = _wcsicmp(name, face) == 0;
        SelectObject(dc, old);
        DeleteObject(f);
    }
    ReleaseDC(nullptr, dc);
    return exists;
}

void MakeFonts() {
    for (HFONT f : {g.title, g.body, g.note, g.bold})
        if (f) DeleteObject(f);
    auto font = [](int px, int weight, const wchar_t* face) {
        return CreateFontW(-g.S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
    };
    const wchar_t* displayFace = L"Segoe UI Variable Display";
    const wchar_t* textFace = L"Segoe UI Variable Text";
    switch (CurrentLang()) {
        case Lang::ZhCN:
            displayFace = L"Microsoft YaHei UI";
            textFace = L"Microsoft YaHei UI";
            break;
        case Lang::ZhTW:
            displayFace = L"Microsoft JhengHei UI";
            textFace = L"Microsoft JhengHei UI";
            break;
        case Lang::Ja:
            displayFace = L"Yu Gothic UI";
            textFace = L"Yu Gothic UI";
            break;
        case Lang::En:
        case Lang::De:
        case Lang::Es:
        case Lang::Fr:
        default:
            break;
    }
    if (!FaceExists(displayFace)) displayFace = L"Segoe UI";
    if (!FaceExists(textFace)) textFace = L"Segoe UI";
    g.title = font(28, FW_SEMIBOLD, displayFace);
    g.body = font(15, FW_NORMAL, textFace);
    g.note = font(13, FW_NORMAL, textFace);
    g.bold = font(15, FW_SEMIBOLD, textFace);
}

void Fill(HDC dc, const RECT& r, const Rgb& c, int radius = 0) {
    HBRUSH b = CreateSolidBrush(c.c());
    HPEN p = CreatePen(PS_SOLID, 1, c.c());
    auto ob = SelectObject(dc, b);
    auto op = SelectObject(dc, p);
    if (radius) RoundRect(dc, r.left, r.top, r.right, r.bottom, radius * 2, radius * 2);
    else Rectangle(dc, r.left, r.top, r.right, r.bottom);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(p);
}

void Outline(HDC dc, const RECT& r, const Rgb& c, int width, int radius) {
    HPEN p = CreatePen(PS_INSIDEFRAME, width, c.c());
    auto op = SelectObject(dc, p);
    auto ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius * 2, radius * 2);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(p);
}

// Draws wrapped text at (x, y), at most `w` wide; returns its height.
int Text(HDC dc, const std::wstring& s, int x, int y, int w, HFONT font, const Rgb& color, UINT extra = 0) {
    SelectObject(dc, font);
    SetTextColor(dc, color.c());
    RECT r{x, y, x + w, y + 10000};
    DrawTextW(dc, s.c_str(), -1, &r, DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT | extra);
    const int h = r.bottom - r.top;
    r.right = x + w;
    DrawTextW(dc, s.c_str(), -1, &r, DT_WORDBREAK | DT_NOPREFIX | extra);
    return h;
}

void AddButton(const std::wstring& label, int style, RECT r, std::function<void()> run) {
    g.items.push_back({Item::Button, r, label, style, nullptr, std::move(run)});
}

void StartWork();
void Close() { DestroyWindow(g.hwnd); }

void OpenOrWakeStreamerAsync(const std::wstring& exePath) {
    if (g.launcher.joinable()) g.launcher.join();
    g.launcher = std::thread([exePath] { OpenOrWakeStreamerSync(exePath); });
}

void PickFolder() {
    IFileOpenDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&d)))) return;
    DWORD opts = 0;
    d->GetOptions(&opts);
    d->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    d->SetTitle(S().pickFolderTitle);
    IShellItem* item = nullptr;
    if (SUCCEEDED(d->Show(g.hwnd)) && SUCCEEDED(d->GetResult(&item))) {
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            std::wstring p = path;
            // A folder of its own, as uninstalling removes it.
            if (fs::path(p).filename() != L"RinCast") p = (fs::path(p) / L"RinCast").wstring();
            g.options.dir = p;
            CoTaskMemFree(path);
        }
        item->Release();
    }
    d->Release();
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

// Lays out and paints the page; the clickable parts are collected in g.items.
void Paint(HDC dc, const RECT& client) {
    g.items.clear();
    Fill(dc, client, kBg);
    SetBkMode(dc, TRANSPARENT);
    const UiStrings& ui = S();
    const int bh = g.S(40), by = client.bottom - g.S(24) - bh;
    const RECT card{g.S(20), g.S(18), client.right - g.S(20), by - g.S(16)};
    Fill(dc, card, kSurface, g.S(12));
    Outline(dc, card, kLine, std::max(1, g.S(1)), g.S(12));
    const int pad = g.S(40), w = client.right - 2 * pad;
    int y = card.top + g.S(20);
    const int contentBottom = card.bottom - g.S(12);
    const bool install = g.mode == Mode::Install;
    auto heading = [&](const std::wstring& s) {
        const int iconSz = g.S(32);
        const int iconGap = g.S(12);
        HICON icon = GetBrandIcon(iconSz);
        const int tx = icon ? pad + iconSz + iconGap : pad;
        const int tw = icon ? std::max(0, w - iconSz - iconGap) : w;
        const int th = Text(dc, s, tx, y, tw, g.title, kText);
        const int rowH = std::max(th, icon ? iconSz : 0);
        if (icon) {
            const int iy = y + (rowH - iconSz) / 2;
            DrawIconEx(dc, pad, iy, icon, iconSz, iconSz, 0, nullptr, DI_NORMAL);
        }
        y += rowH + g.S(10);
    };
    auto para = [&](const std::wstring& s, const Rgb& c = kMuted) { y += Text(dc, s, pad, y, w, g.body, c) + g.S(14); };
    // Like para, but a paragraph longer than the card's remaining space is clipped with an
    // ellipsis instead of running under the button row (long localized error texts can do this).
    auto paraClamped = [&](const std::wstring& s, const Rgb& c) {
        SelectObject(dc, g.body);
        RECT mr{pad, y, pad + w, y + 10000};
        DrawTextW(dc, s.c_str(), -1, &mr, DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
        const int h = mr.bottom - mr.top;
        if (y + h <= contentBottom) {
            y += Text(dc, s, pad, y, w, g.body, c) + g.S(14);
            return;
        }
        const int avail = contentBottom - y;
        if (avail > g.S(12)) {
            RECT rr{pad, y, pad + w, y + avail};
            SetTextColor(dc, c.c());
            DrawTextW(dc, s.c_str(), -1, &rr, DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
            y += avail;
        }
    };
    auto measureButtonW = [&](const std::wstring& label, int minDip) {
        SelectObject(dc, g.bold);
        RECT mr{0, 0, 0, 0};
        DrawTextW(dc, label.c_str(), -1, &mr, DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
        const int maxW = std::max(g.S(minDip), int(card.right - card.left));
        return std::min(maxW, std::max(g.S(minDip), int(mr.right - mr.left) + g.S(32)));
    };
    auto addBottomPair = [&](const std::wstring& secLabel, std::function<void()> secRun,
                             const std::wstring& priLabel, int priStyle, std::function<void()> priRun) {
        const int gap = g.S(12);
        const int rw = measureButtonW(priLabel, 150);
        const int lw = measureButtonW(secLabel, 150);
        const RECT rightBtn{card.right - rw, by, card.right, by + bh};
        const RECT leftBtn{std::max(int(card.left), int(rightBtn.left) - gap - lw), by, rightBtn.left - gap, by + bh};
        AddButton(secLabel, 0, leftBtn, std::move(secRun));
        AddButton(priLabel, priStyle, rightBtn, std::move(priRun));
    };
    auto addBottomSingle = [&](const std::wstring& label, int style, std::function<void()> run) {
        const int rw = measureButtonW(label, 150);
        AddButton(label, style, RECT{card.right - rw, by, card.right, by + bh}, std::move(run));
    };
    auto addCheck = [&](const std::wstring& label, bool* valuePtr, int minHeightDip, int gapAfterDip) {
        const RECT rowBase{pad - g.S(8), y, pad + w, y};
        const int tx = rowBase.left + g.S(30) + g.S(12);
        const int tw = std::max(g.S(40), int(rowBase.right) - tx - g.S(8));
        const size_t nl = label.find(L'\n');
        auto measureTextH = [&](const std::wstring& s, HFONT f) {
            SelectObject(dc, f);
            RECT mr{0, 0, tw, 10000};
            DrawTextW(dc, s.c_str(), -1, &mr, DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
            return int(mr.bottom - mr.top);
        };
        int h = g.S(9) + measureTextH(label.substr(0, nl), g.body) + g.S(9);
        if (nl != std::wstring::npos) {
            h += g.S(2) + measureTextH(label.substr(nl + 1), g.note);
        }
        h = std::max(h, g.S(minHeightDip));
        g.items.push_back({Item::Check, RECT{rowBase.left, y, rowBase.right, y + h}, label, 0, valuePtr, nullptr});
        y += h + g.S(gapAfterDip);
    };

    switch (g.page) {
        case Page::Choose:
            if (install) {
                heading(g.updating ? (g.installedVersion == g.newVersion ? ui.headingReinstall : ui.headingUpdate)
                                   : ui.headingInstall);
                para(g.updating ? FormatUpdateDesc(ui, g.installedVersion, g.newVersion)
                                : std::wstring(ui.descInstall));
                y += g.S(4);
                Text(dc, ui.labelFolder, pad, y, w, g.note, kMuted);
                y += g.S(20);
                const int changeW = measureButtonW(ui.btnChange, 110);
                const RECT pathWell{pad, y, pad + w - (g.updating ? 0 : changeW + g.S(12)), y + g.S(38)};
                Fill(dc, pathWell, kSurfaceSubtle, g.S(8));
                Outline(dc, pathWell, kLine, std::max(1, g.S(1)), g.S(8));
                Text(dc, g.options.dir, pathWell.left + g.S(12), y + g.S(9), pathWell.right - pathWell.left - g.S(24), g.body,
                     g.updating ? kMuted : kText, DT_PATH_ELLIPSIS | DT_SINGLELINE);
                if (!g.updating) AddButton(ui.btnChange, 0, RECT{pad + w - changeW, y, pad + w, y + g.S(38)}, PickFolder);
                y += g.S(52);
                addCheck(ui.checkPublic, &g.options.allowPublic, 58, 8);
                addCheck(ui.checkOpenWhenDone, &g.openWhenDone, 38, 12);
                if (ProcessRunning(L"vrserver.exe") || ProcessRunning(L"RinCast Streamer.exe"))
                    para(ui.warnClosingApps, kWarn);
                addBottomPair(ui.btnCancel, Close, g.updating ? ui.btnUpdate : ui.btnInstall, 1, StartWork);
            } else {
                heading(ui.headingRemove);
                para(ui.descRemove);
                para(ui.warnDeleteSettings, kWarn);
                y += g.S(6);
                addCheck(ui.checkKeepSettings, &g.options.keepSettings, 68, 8);
                addBottomPair(ui.btnCancel, Close, ui.btnRemove, 2, StartWork);
            }
            break;
        case Page::Working: {
            heading(install ? (g.updating ? ui.headingUpdating : ui.headingInstalling) : ui.headingRemoving);
            para(g.step.empty() ? std::wstring(ui.stepStarting) : g.step);
            // install.ps1 emits at most six Step lines on a full install; the bar fills as they
            // pass and never pretends past that. The sliver keeps it visible that work started.
            const RECT track{pad, y + g.S(6), pad + w, y + g.S(14)};
            Fill(dc, track, kSurfaceSubtle, g.S(4));
            RECT done = track;
            done.right = track.left + (track.right - track.left) * std::min(g.steps, 6) / 6;
            if (done.right - done.left < g.S(8)) done.right = done.left + g.S(8);
            if (done.right > track.right) done.right = track.right;
            Fill(dc, done, kAccent, g.S(4));
            break;
        }
        case Page::Done:
            if (install) {
                heading(g.updating ? ui.headingUpdated : ui.headingInstalled);
                para(ui.descInstalled);
                g.items.push_back({Item::Link, RECT{pad, y, pad + w, y + g.S(24)},
                                   ui.linkGetQuest, 0, nullptr, [] { OpenAsUser(kDownloadUrl); }});
                y += g.S(40);
            } else {
                heading(ui.headingRemoved);
                // uninstall.ps1 keeps %LOCALAPPDATA%\RinCast even without -KeepSettings when it
                // could not restore the default audio devices: replaced-audio-defaults.txt in
                // there is what a later manual restore needs, and it warns with this sentence.
                bool audioRestoreFailed = false;
                bool settingsKeptElevated = false;
                for (const auto& wtext : g.warnings) {
                    if (wtext.find(L"Default audio devices could not be restored") != std::wstring::npos) {
                        audioRestoreFailed = true;
                        break;
                    }
                    if (wtext.find(L"were kept (this uninstall ran elevated)") != std::wstring::npos) {
                        settingsKeptElevated = true;
                    }
                }
                if (g.options.keepSettings || settingsKeptElevated)
                    para(ui.descRemovedKept);
                else if (audioRestoreFailed)
                    para(ui.descRemovedAudioWarn);
                else
                    para(ui.descRemovedDeleted);
            }
            for (const auto& wtext : g.warnings) {
                if (y + g.S(36) >= contentBottom) break;
                para(wtext, kWarn);
            }
            if (install && !g.openWhenDone) {
                addBottomPair(ui.btnClose, Close, ui.btnOpenStreamer, 1, [] {
                    OpenOrWakeStreamerAsync((fs::path(g.options.dir) / L"RinCast Streamer.exe").wstring());
                    Close();
                });
            } else {
                addBottomSingle(ui.btnClose, 1, Close);
            }
            break;
        case Page::Failed:
            heading(install ? (g.exitCode == 2 ? ui.headingPartial : ui.headingInstallFailed) : ui.headingRemoveFailed);
            paraClamped(g.error.empty() ? std::wstring(ui.errUnknown) : g.error, kText);
            if (install && g.exitCode == 2) {
                // Exit 2 means the program is on disk and only some steps failed: still tell the
                // user the next move, same as the Done page, instead of a dead end.
                paraClamped(ui.descInstalled, kMuted);
                if (y + g.S(24) <= contentBottom)
                    g.items.push_back({Item::Link, RECT{pad, y, pad + w, y + g.S(24)},
                                       ui.linkGetQuest, 0, nullptr, [] { OpenAsUser(kDownloadUrl); }});
                y += g.S(40);
            }
            if (!g.warnings.empty()) {
                para(FormatIssuesLabel(ui, g.warnings.size()), kWarn);
                // Reserve the "Show the details" row while there is a log. HitTest returns the
                // first rect containing the point, so a link pushed past `by` would sit on top
                // of the Close button and swallow the clicks meant to dismiss this page.
                const int linkRoom = g.log.empty() ? 0 : g.S(32);
                for (const auto& wtext : g.warnings) {
                    if (y + g.S(56) + linkRoom >= contentBottom) break;
                    para(L"- " + wtext, kWarn);
                }
            }
            if (!g.log.empty() && y + g.S(24) <= contentBottom)
                g.items.push_back({Item::Link, RECT{pad, y, pad + w, y + g.S(24)},
                                   ui.linkShowDetails, 0, nullptr, [] {
                                       wchar_t temp[MAX_PATH];
                                       const DWORD tlen = GetTempPathW(MAX_PATH, temp);
                                       if (tlen == 0 || tlen >= MAX_PATH) return;
                                       const std::string utf8 = Narrow(g.log);
                                       const ULONGLONG tick = GetTickCount64();
                                       const DWORD pid = GetCurrentProcessId();
                                       for (int attempt = 0; attempt < 16; ++attempt) {
                                           const fs::path p = fs::path(temp) / (L"RinCast-Setup-" + std::to_wstring(pid) + L"-" +
                                                                                std::to_wstring(tick) + L"-" + std::to_wstring(attempt) + L".txt");
                                           HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                                                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                                           if (h == INVALID_HANDLE_VALUE) continue;
                                           DWORD written = 0;
                                           const BOOL ok = utf8.empty() || WriteFile(h, utf8.data(), DWORD(utf8.size()), &written, nullptr);
                                           CloseHandle(h);
                                           if (ok) {
                                               OpenAsUser(p.wstring());
                                           }
                                           break;
                                       }
                                   }});
            addBottomSingle(ui.btnClose, 1, Close);
            break;
    }

    // Keyboard caret: with no real child windows, Tab/Space/Enter drive the same hit-test list the
    // mouse uses. A page gets the primary button (always added last) unless the user moved focus.
    if (g.focus < 0 || g.focus >= int(g.items.size())) {
        g.focus = -1;
        for (int i = int(g.items.size()) - 1; i >= 0; --i)
            if (g.items[i].kind == Item::Button) { g.focus = i; break; }
        if (g.focus < 0 && !g.items.empty()) g.focus = 0;
    }

    // Controls, in order; the one under the pointer gets a lighter background.
    for (size_t i = 0; i < g.items.size(); i++) {
        const Item& it = g.items[i];
        const bool hot = int(i) == g.hot, down = int(i) == g.pressed, focused = int(i) == g.focus;
        switch (it.kind) {
            case Item::Button: {
                const Rgb bg = it.style == 1 ? (down ? kAccent : hot ? kAccentHover : kAccent)
                               : it.style == 2 ? (down ? kDanger : hot ? kDangerHover : kDanger)
                                               : (down ? kControlPress : hot ? kControlHover : kControl);
                Fill(dc, it.r, bg, g.S(8));
                SelectObject(dc, g.bold);
                SetTextColor(dc, (it.style == 1 || it.style == 2 ? kAccentInk : kText).c());
                RECT r = it.r;
                DrawTextW(dc, it.label.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                if (focused)
                    Outline(dc, RECT{it.r.left - g.S(3), it.r.top - g.S(3), it.r.right + g.S(3), it.r.bottom + g.S(3)},
                            kAccent, std::max(1, g.S(2)), g.S(10));
                break;
            }
            case Item::Check: {
                if (hot) Fill(dc, it.r, kHoverRow, g.S(8));
                if (focused) Outline(dc, it.r, kAccent, std::max(1, g.S(2)), g.S(8));
                const RECT box{it.r.left + g.S(8), it.r.top + g.S(9), it.r.left + g.S(30), it.r.top + g.S(31)};
                if (*it.value) {
                    Fill(dc, box, kAccent, g.S(6));
                    HPEN p = CreatePen(PS_SOLID, g.S(2), kAccentInk.c());
                    auto op = SelectObject(dc, p);
                    MoveToEx(dc, box.left + g.S(5), box.top + g.S(11), nullptr);
                    LineTo(dc, box.left + g.S(9), box.top + g.S(15));
                    LineTo(dc, box.left + g.S(17), box.top + g.S(6));
                    SelectObject(dc, op);
                    DeleteObject(p);
                } else {
                    Fill(dc, box, kSurface, g.S(6));
                    Outline(dc, box, kEdge, std::max(1, g.S(2)), g.S(6));
                }
                const size_t nl = it.label.find(L'\n');
                const int tx = box.right + g.S(12), tw = it.r.right - tx - g.S(8);
                const int th = Text(dc, it.label.substr(0, nl), tx, it.r.top + g.S(9), tw, g.body, kText);
                if (nl != std::wstring::npos) Text(dc, it.label.substr(nl + 1), tx, it.r.top + g.S(11) + th, tw, g.note, kMuted);
                break;
            }
            case Item::Link: {
                HFONT f = g.body;
                LOGFONTW lf;
                GetObjectW(f, sizeof(lf), &lf);
                lf.lfUnderline = hot || focused;
                HFONT u = CreateFontIndirectW(&lf);
                Text(dc, it.label, it.r.left, it.r.top, it.r.right - it.r.left, u, hot ? kAccentHover : kAccent);
                DeleteObject(u);
                break;
            }
        }
    }
}

void Repaint() {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(g.hwnd, &ps);
    RECT client;
    GetClientRect(g.hwnd, &client);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, client.right, client.bottom);
    auto old = SelectObject(mem, bmp);
    Paint(mem, client);
    BitBlt(dc, 0, 0, client.right, client.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(g.hwnd, &ps);
}

int HitTest(int x, int y) {
    for (size_t i = 0; i < g.items.size(); i++)
        if (PtInRect(&g.items[i].r, POINT{x, y})) return int(i);
    return -1;
}

void Activate(int i) {
    if (i < 0 || i >= int(g.items.size())) return;
    Item it = g.items[i];
    if (it.kind == Item::Check) *it.value = !*it.value;
    else if (it.run) it.run();
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

void StartWork() {
    if (g.page == Page::Working || g.worker.joinable()) return;
    g.page = Page::Working;
    g.items.clear();
    g.hot = -1;
    g.pressed = -1;
    g.focus = -1;
    g.steps = 0;
    g.exitCode = 0;
    g.warnings.clear();
    InvalidateRect(g.hwnd, nullptr, FALSE);
    HWND hwnd = g.hwnd;
    const Options o = g.options;
    g.worker = std::thread([hwnd, o] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        Progress p;
        p.step = [hwnd](const std::wstring& s) { PostMessageW(hwnd, WM_STEP, 0, LPARAM(new std::wstring(s))); };
        p.warning = [hwnd](const std::wstring& s) { PostMessageW(hwnd, WM_WARN, 0, LPARAM(new std::wstring(s))); };
        auto* error = new std::wstring;
        auto* log = new std::wstring;
        const int code = Work(o, p, *error, *log);
        PostMessageW(hwnd, WM_FINISHED, WPARAM(code), LPARAM(new std::pair<std::wstring, std::wstring>(*error, *log)));
        delete error;
        delete log;
    });
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: Repaint(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEMOVE: {
            const int hot = HitTest(short(LOWORD(lp)), short(HIWORD(lp)));
            if (hot != g.hot) {
                g.hot = hot;
                InvalidateRect(hwnd, nullptr, FALSE);
                TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&t);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            g.hot = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, g.hot >= 0 ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_LBUTTONDOWN:
            g.pressed = HitTest(short(LOWORD(lp)), short(HIWORD(lp)));
            if (g.pressed >= 0) g.focus = g.pressed;  // clicking sets the keyboard caret too
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP: {
            ReleaseCapture();
            const int at = HitTest(short(LOWORD(lp)), short(HIWORD(lp)));
            const int was = g.pressed;
            g.pressed = -1;
            if (at >= 0 && at == was) Activate(at);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN:
            // Enter: the focused button, else the page's main button. Space: the focused item.
            // Tab/Shift+Tab: walk the hit-test list. Escape: cancel or close, unless it's busy.
            if (wp == VK_RETURN) {
                if (g.page != Page::Working && g.focus >= 0 && g.focus < int(g.items.size()) &&
                    g.items[g.focus].kind == Item::Button)
                    return Activate(g.focus), 0;
                for (int i = int(g.items.size()) - 1; i >= 0; i--)
                    if (g.items[i].kind == Item::Button && g.items[i].style != 0) return Activate(i), 0;
            } else if (wp == VK_SPACE && g.page != Page::Working) {
                if (g.focus >= 0 && g.focus < int(g.items.size())) Activate(g.focus);
            } else if (wp == VK_TAB && g.page != Page::Working && !g.items.empty()) {
                const int n = int(g.items.size());
                const bool back = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                g.focus = g.focus < 0 ? (back ? n - 1 : 0) : (g.focus + (back ? n - 1 : 1)) % n;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (wp == VK_ESCAPE && g.page != Page::Working) {
                Close();
            }
            return 0;
        case WM_STEP: {
            auto* s = reinterpret_cast<std::wstring*>(lp);
            g.step = *s;
            g.steps++;
            delete s;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_WARN: {
            auto* s = reinterpret_cast<std::wstring*>(lp);
            g.warnings.push_back(*s);
            delete s;
            return 0;
        }
        case WM_FINISHED: {
            auto* r = reinterpret_cast<std::pair<std::wstring, std::wstring>*>(lp);
            g.error = r->first;
            g.log = r->second;
            delete r;
            if (g.worker.joinable()) g.worker.join();
            g.exitCode = int(wp);
            g.page = wp == 0 ? Page::Done : Page::Failed;
            g.focus = -1;
            if (g.page == Page::Done && g.mode == Mode::Install && g.openWhenDone)
                OpenOrWakeStreamerAsync((fs::path(g.options.dir) / L"RinCast Streamer.exe").wstring());
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_CLOSE:
            if (g.page == Page::Working) return 0;  // half an install is worse than waiting
            break;
        case WM_DPICHANGED: {
            g.dpi = HIWORD(wp);
            MakeFonts();
            const RECT* r = reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
            return 0;
        }
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int RunWindow(HINSTANCE inst) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"RinCastSetup";
    RegisterClassExW(&wc);
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    g.hwnd = CreateWindowExW(0, wc.lpszClassName,
                             g.mode == Mode::Install ? S().windowInstall : S().windowUninstall,
                             style, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, nullptr, inst, nullptr);
    g.dpi = GetDpiForWindow(g.hwnd);
    MakeFonts();
    // Light Aero Paper title bar matching the window canvas (Windows 11; falls back to default light bar on Windows 10).
    const BOOL dark = FALSE;
    DwmSetWindowAttribute(g.hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    const COLORREF captionBg = kBg.c();
    DwmSetWindowAttribute(g.hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &captionBg, sizeof(captionBg));
    const COLORREF captionText = kText.c();
    DwmSetWindowAttribute(g.hwnd, 36 /*DWMWA_TEXT_COLOR*/, &captionText, sizeof(captionText));
    RECT r{0, 0, g.S(600), g.S(460)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, g.dpi);
    int w = r.right - r.left, h = r.bottom - r.top;
    // Center on the monitor the pointer is on (that's where the dialog just appeared from a
    // double-click), and clamp to its work area: at 200% scaling on a small laptop screen a
    // fixed 1200x920 window would otherwise hang off the bottom and hide the buttons.
    MONITORINFO mi{sizeof(mi)};
    POINT pt{};
    GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(mon, &mi)) {
        mon = MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST);
        GetMonitorInfoW(mon, &mi);
    }
    const int workW = mi.rcWork.right - mi.rcWork.left - g.S(16), workH = mi.rcWork.bottom - mi.rcWork.top - g.S(16);
    if (w > workW) w = workW;
    if (h > workH) h = workH;
    const int x = std::max(mi.rcWork.left + g.S(8), (mi.rcWork.left + mi.rcWork.right - w) / 2);
    const int yPos = std::max(mi.rcWork.top + g.S(8), (mi.rcWork.top + mi.rcWork.bottom - h) / 2);
    SetWindowPos(g.hwnd, nullptr, x, yPos, w, h, SWP_NOZORDER);
    ShowWindow(g.hwnd, SW_SHOWNORMAL);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g.worker.joinable()) g.worker.join();
    if (g.launcher.joinable()) g.launcher.join();
    DestroyBrandIcon();
    return g.page == Page::Failed ? (g.exitCode != 0 ? g.exitCode : 1) : 0;
}

// For developers: a page as a picture, without running anything. Pages: choose, update, working,
// done, failed, remove, removed.
bool Render(const std::wstring& page, const fs::path& out) {
    g.dpi = 144;
    MakeFonts();
    g.options.dir = L"C:\\Users\\Example\\AppData\\Local\\Programs\\RinCast";
    g.mode = page == L"remove" || page == L"removed" ? Mode::Uninstall : Mode::Install;
    g.updating = page == L"update";
    g.installedVersion = L"0.9.0";
    g.page = page == L"working" ? Page::Working : page == L"done" || page == L"removed" ? Page::Done
             : page == L"failed"                ? Page::Failed
                                                : Page::Choose;
    g.step = L"Adding firewall rules";
    g.steps = 3;
    g.error = L"C:\\Users\\Example\\AppData\\Local\\Programs\\RinCast already contains other files. Choose an empty folder.";
    g.log = L"log";
    const int w = g.S(600), h = g.S(460);
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    auto old = SelectObject(dc, bmp);
    Paint(dc, RECT{0, 0, w, h});
    GdiFlush();
    BITMAPFILEHEADER fh{0x4D42, DWORD(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + w * h * 4), 0, 0,
                        sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
    std::ofstream f(out, std::ios::binary);
    f.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    f.write(reinterpret_cast<const char*>(&bi.bmiHeader), sizeof(bi.bmiHeader));
    f.write(static_cast<const char*>(bits), std::streamsize(w) * h * 4);
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    DestroyBrandIcon();
    return bool(f);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args(argv + 1, argv + argc);
    LocalFree(argv);
    auto has = [&](const wchar_t* a) { return std::find(args.begin(), args.end(), a) != args.end(); };
    auto value = [&](const wchar_t* a) {
        auto it = std::find(args.begin(), args.end(), a);
        return it != args.end() && it + 1 != args.end() ? *(it + 1) : std::wstring();
    };

#ifndef RC_UNINSTALLER
    if (args.size() == 3 && args[0] == L"--pack") return Pack(args[1], args[2]) ? 0 : 1;
    if (args.size() == 2 && args[0] == L"--extract") return HasPayload() && Extract(args[1]) ? 0 : 1;
#endif
    if (args.size() == 3 && args[0] == L"--render") return Render(args[1], args[2]) ? 0 : 1;

    // Interactive install/uninstall needs administrator rights for Program Files and RinCastService.
    {
        HANDLE tok = nullptr;
        TOKEN_ELEVATION el{};
        DWORD sz = 0;
        const bool elevated = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) &&
                              GetTokenInformation(tok, TokenElevation, &el, sizeof(el), &sz) && el.TokenIsElevated;
        if (tok) CloseHandle(tok);
        if (!elevated && !has(L"--no-elevate")) {
            std::wstring params;
            for (const auto& a : args) {
                if (!params.empty()) params += L' ';
                params += QuoteArg(a);
            }
            const fs::path selfExe = SelfPath();
            SHELLEXECUTEINFOW sei{sizeof(sei)};
            sei.fMask = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.lpFile = selfExe.c_str();
            sei.lpParameters = params.c_str();
            sei.nShow = SW_SHOWNORMAL;
            if (!ShellExecuteExW(&sei)) {
                if (!has(L"--quiet")) {
                    MessageBoxW(nullptr, S().msgAdminRequired, S().windowInstall, MB_ICONWARNING);
                }
                return 1;
            }
            if (has(L"--quiet") && sei.hProcess) {
                WaitForSingleObject(sei.hProcess, INFINITE);
                DWORD code = 0;
                GetExitCodeProcess(sei.hProcess, &code);
                CloseHandle(sei.hProcess);
                return int(code);
            }
            if (sei.hProcess) CloseHandle(sei.hProcess);
            return 0;
        }
    }

    const bool quiet = has(L"--quiet");
    const fs::path self = SelfPath();
#ifdef RC_UNINSTALLER
    // This build has no payload: it only removes an install.
    g.mode = Mode::Uninstall;
#else
    g.mode = has(L"--uninstall") || (!HasPayload() && self.filename().wstring().rfind(L"Uninstall", 0) == 0) ? Mode::Uninstall
                                                                                                            : Mode::Install;
    if (g.mode == Mode::Install && !HasPayload()) {
        MessageBoxW(nullptr, S().msgMissingPayload, S().windowInstall, MB_ICONERROR);
        return 1;
    }
#endif
    g.installedVersion = RegString(L"DisplayVersion");
    const std::wstring hklmInstalledAt = RegStringIn(HKEY_LOCAL_MACHINE, L"InstallLocation");
    const std::wstring installedAt = !hklmInstalledAt.empty() ? hklmInstalledAt : RegStringIn(HKEY_CURRENT_USER, L"InstallLocation");
    g.updating = g.mode == Mode::Install && !installedAt.empty();
    wchar_t progFiles[MAX_PATH]{};
    SHGetFolderPathW(nullptr, CSIDL_PROGRAM_FILES, nullptr, 0, progFiles);
    const std::wstring defaultProgDir = (fs::path(progFiles) / L"RinCast").wstring();
    // Legacy 2.0/2.1.x installs lived in user-writable %LOCALAPPDATA%\Programs\RinCast;
    // migrate them to %ProgramFiles%\RinCast during upgrade so RinCastService never runs from a user-writable path.
    if (g.mode == Mode::Uninstall) {
        if (has(L"--from-temp") && !value(L"--dir").empty()) {
            g.options.dir = value(L"--dir");
        } else {
            std::error_code ec;
            const fs::path selfDir = self.parent_path();
            if (fs::exists(selfDir / L"uninstall.ps1", ec) && fs::exists(selfDir / L".rincast-install", ec)) {
                g.options.dir = selfDir.wstring();
            } else {
                const std::wstring hklmLoc = RegStringIn(HKEY_LOCAL_MACHINE, L"InstallLocation");
                g.options.dir = !hklmLoc.empty() ? hklmLoc : defaultProgDir;
            }
            if (!value(L"--dir").empty()) g.options.dir = value(L"--dir");
        }
    } else {
        g.options.dir = (!hklmInstalledAt.empty() && IsAdminOnlyPathAcl(hklmInstalledAt))
                            ? hklmInstalledAt : defaultProgDir;
        if (!value(L"--dir").empty()) g.options.dir = value(L"--dir");
    }
    g.options.allowPublic = has(L"--allow-public");
    g.options.keepSettings = has(L"--keep-settings");
    g.options.allowPartial = has(L"--allow-partial");

    if (g.mode == Mode::Uninstall) {
        // The uninstaller lives in the folder it removes: run from a copy outside it.
        if (!has(L"--from-temp")) {
            fs::path copyDir;
            std::error_code ec;
            if (CreateAdminStagingDir(L"RinCast-Uninstall-", copyDir)) {
                const fs::path copy = copyDir / L"Uninstall RinCast.exe";
                fs::copy_file(self, copy, fs::copy_options::overwrite_existing, ec);
                if (!ec && IsSafeInstallDirArg(g.options.dir)) {
                    std::wstring cmd =
                        QuoteArg(copy.wstring()) + L" --uninstall --from-temp --dir " + QuoteArg(g.options.dir);
                    if (quiet) cmd += L" --quiet";
                    if (g.options.keepSettings) cmd += L" --keep-settings";
                    STARTUPINFOW si{sizeof(si)};
                    PROCESS_INFORMATION pi{};
                    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, copyDir.c_str(), &si, &pi)) {
                        WaitForSingleObject(pi.hProcess, quiet ? INFINITE : 0);
                        DWORD code = 0;
                        GetExitCodeProcess(pi.hProcess, &code);
                        CloseHandle(pi.hProcess);
                        CloseHandle(pi.hThread);
                        return quiet ? int(code) : 0;
                    }
                }
            }
            if (!copyDir.empty()) fs::remove_all(copyDir, ec);
            if (!quiet) {
                MessageBoxW(nullptr,
                            L"Failed to launch the uninstaller from a temporary folder. "
                            L"Close RinCast and try uninstalling again.",
                            L"RinCast Uninstall", MB_OK | MB_ICONERROR);
            }
            return 1;
        } else {
            MoveFileExW(self.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);  // the copy goes on the next restart
            MoveFileExW(self.parent_path().c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (quiet) {
        Progress p{[](const std::wstring&) {}, [](const std::wstring&) {}};
        std::wstring error, log;
        return Work(g.options, p, error, log);
    }
    return RunWindow(inst);
}
