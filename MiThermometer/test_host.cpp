// test_host.cpp — 模拟 TrafficMonitor 宿主, 验证 MiThermometer.dll 接口与实机 BLE 解密
// 用法: test_host.exe <MAC> <BINDKEY> [监听秒数, 默认70]
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <cstdio>
#include <cstdlib>

#include "PluginInterface.h"

typedef ITMPlugin* (*PF_GetInstance)();

int wmain(int argc, wchar_t* argv[]) {
    _setmode(_fileno(stdout), _O_U16TEXT);

    if (argc < 3) {
        wprintf(L"用法: test_host.exe <MAC> <BINDKEY> [秒数]\n");
        return 1;
    }
    int wait_sec = (argc >= 4) ? _wtoi(argv[3]) : 70;
    if (wait_sec < 5) wait_sec = 5;

    // 准备临时配置目录并写入 mi_thermometer.ini
    wchar_t cfg_dir[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, cfg_dir);
    wcscat_s(cfg_dir, L"tm_mi_thermometer_test");
    CreateDirectoryW(cfg_dir, nullptr);
    wchar_t ini_path[MAX_PATH] = L"";
    swprintf_s(ini_path, L"%ls\\mi_thermometer.ini", cfg_dir);
    WritePrivateProfileStringW(L"device", L"name", L"卧室温湿度计", ini_path);
    WritePrivateProfileStringW(L"device", L"mac", argv[1], ini_path);
    WritePrivateProfileStringW(L"device", L"bindkey", argv[2], ini_path);

    HMODULE dll = LoadLibraryW(L"MiThermometer.dll");
    if (dll == nullptr) {
        wprintf(L"LoadLibrary 失败: %lu\n", GetLastError());
        return 1;
    }
    auto get_instance = (PF_GetInstance)GetProcAddress(dll, "TMPluginGetInstance");
    if (get_instance == nullptr) {
        wprintf(L"没有导出 TMPluginGetInstance\n");
        return 1;
    }

    ITMPlugin* plugin = get_instance();
    wprintf(L"插件已加载: %ls  API=%d  版本 %ls\n",
            plugin->GetInfo(ITMPlugin::TMI_NAME), plugin->GetAPIVersion(),
            plugin->GetInfo(ITMPlugin::TMI_VERSION));

    plugin->OnExtenedInfo(ITMPlugin::EI_CONFIG_DIR, cfg_dir);
    plugin->OnInitialize(nullptr);

    for (int idx = 0; ; ++idx) {
        IPluginItem* it = plugin->GetItem(idx);
        if (!it) break;
        wprintf(L"显示项[%d]: %ls (%ls) 标签=%ls 样例=%ls\n",
                idx, it->GetItemName(), it->GetItemId(),
                it->GetItemLableText(), it->GetItemValueSampleText());
    }
    wprintf(L"\n");

    int rounds = wait_sec / 5;
    for (int i = 1; i <= rounds; ++i) {
        Sleep(5000);
        plugin->DataRequired();
        wprintf(L"[t=%02ds] 合并=%ls | 温度=%ls | 湿度=%ls | 电量=%ls\n提示: %ls\n\n",
                i * 5,
                plugin->GetItem(0)->GetItemValueText(),
                plugin->GetItem(1)->GetItemValueText(),
                plugin->GetItem(2)->GetItemValueText(),
                plugin->GetItem(3)->GetItemValueText(),
                plugin->GetTooltipInfo());
    }

    // 冒烟测试选项对话框
    HANDLE auto_ok = CreateThread(nullptr, 0,
        [](LPVOID) -> DWORD {
            for (int i = 0; i < 50; ++i) {
                Sleep(100);
                HWND dlg = FindWindowW(L"#32770", L"小米温湿度计 设置");
                if (dlg != nullptr) {
                    PostMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDOK, 0), 0);
                    break;
                }
            }
            return 0;
        }, nullptr, 0, nullptr);
    auto opt = plugin->ShowOptionsDialog(nullptr);
    wprintf(L"ShowOptionsDialog -> %d\n", (int)opt);
    if (auto_ok) { WaitForSingleObject(auto_ok, 2000); CloseHandle(auto_ok); }

    FreeLibrary(dll);
    wprintf(L"DLL 已卸载, 测试结束\n");
    return 0;
}
