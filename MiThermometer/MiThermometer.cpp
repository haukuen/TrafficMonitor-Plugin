// MiThermometer.cpp
// TrafficMonitor 插件: 被动监听小米温湿度计 (LYWSD03MMC 等) MiBeacon v5 加密 BLE 广播,
// 使用 Windows 原生 WinRT BLE Watcher + CNG (bcrypt) AES-128-CCM 本地解密,
// 对设备与米家完全零侵入, 无需刷写第三方固件。
//
// 针对 TrafficMonitor V1.86 (插件 API version 7, x64), 纯 Win32 / C++/WinRT, 无第三方依赖。

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

#include "PluginInterface.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "user32.lib")

using namespace winrt::Windows::Devices::Bluetooth::Advertisement;

// ── 全局配置 (保存在 TrafficMonitor 插件目录 mi_thermometer.ini) ─────────────
static const wchar_t* const INI_FILE = L"mi_thermometer.ini";

struct DeviceConfig {
    bool valid = false;
    uint64_t mac_addr = 0;         // 低 48 位为 MAC (小端序: byte0..5)
    uint8_t bindkey[16] = {};
    wchar_t mac_str[32] = L"";
    wchar_t key_str[40] = L"";
    wchar_t name[64] = L"小米温湿度计";
};

struct SensorState {
    bool has_seen = false;         // 收到过任何 0xFE95 广播 (含心跳)
    bool has_temp = false;
    bool has_humi = false;
    bool has_batt = false;
    bool decrypt_err = false;
    int temp_x10 = 0;              // 0.1 °C
    int humi_x10 = 0;              // 0.1 %
    int battery = 0;               // 0..100 %
    int rssi = 0;
    ULONGLONG last_seen_tick = 0;
    ULONGLONG last_data_tick = 0;
};

static SRWLOCK g_lock = SRWLOCK_INIT;
static DeviceConfig g_cfg;
static SensorState g_state;
static std::atomic<uint32_t> g_cfg_gen{ 1 };

// 返回给 TM 的字符串缓冲 (单线程 UI 调用 GetItemValueText / GetTooltipInfo)
static wchar_t g_buf_th[32] = L"--";
static wchar_t g_buf_temp[24] = L"--";
static wchar_t g_buf_humi[24] = L"--";
static wchar_t g_buf_batt[24] = L"--";
static wchar_t g_sample_temp[24] = L"26.8 °C";
static wchar_t g_sample_humi[24] = L"55.0 %";
static wchar_t g_sample_batt[24] = L"100 %";
static wchar_t g_tooltip[320] = L"小米温湿度计\r\n正在监听蓝牙广播...";

// TM 通过 OnExtenedInfo 推送的显示设置
static std::atomic<bool> g_space_taskbar{ true };
static std::atomic<bool> g_space_main{ true };
static std::atomic<bool> g_draw_taskbar{ true };

static wchar_t g_config_dir[MAX_PATH] = L"";
static HMODULE g_self = nullptr;

static HANDLE g_thread = nullptr;
static HANDLE g_stop_event = nullptr;
static std::atomic<bool> g_running{ false };

// ── Hex / MAC 解析工具 ──────────────────────────────────────────────────────
static int HexVal(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
    if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
    return -1;
}

static bool ParseMacString(const wchar_t* s, uint64_t& out_addr, wchar_t* norm_out, size_t norm_cap) {
    uint8_t b[6] = {};
    int n = 0;
    int hi = -1;
    for (const wchar_t* p = s; *p; ++p) {
        if (*p == L':' || *p == L'-' || *p == L' ') continue;
        int v = HexVal(*p);
        if (v < 0) return false;
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= 6) return false;
            b[n++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    if (n != 6 || hi >= 0) return false;
    out_addr = 0;
    for (int i = 0; i < 6; ++i) {
        out_addr = (out_addr << 8) | b[i];
    }
    swprintf_s(norm_out, norm_cap, L"%02X:%02X:%02X:%02X:%02X:%02X",
               b[0], b[1], b[2], b[3], b[4], b[5]);
    return true;
}

static bool ParseHexKey(const wchar_t* s, uint8_t out_key[16], wchar_t* norm_out, size_t norm_cap) {
    int n = 0;
    int hi = -1;
    for (const wchar_t* p = s; *p; ++p) {
        if (*p == L' ' || *p == L'-' || *p == L':') continue;
        int v = HexVal(*p);
        if (v < 0) return false;
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= 16) return false;
            out_key[n++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    if (n != 16 || hi >= 0) return false;
    for (int i = 0; i < 16; ++i) {
        swprintf_s(norm_out + i * 2, norm_cap - i * 2, L"%02x", out_key[i]);
    }
    return true;
}

// ── INI 配置读写 ────────────────────────────────────────────────────────────
static void LoadSettings() {
    if (g_config_dir[0] == L'\0') return;
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%ls\\%ls", g_config_dir, INI_FILE);

    wchar_t mac_raw[64] = L"";
    wchar_t key_raw[64] = L"";
    wchar_t name_raw[64] = L"";
    GetPrivateProfileStringW(L"device", L"mac", L"", mac_raw, 64, path);
    GetPrivateProfileStringW(L"device", L"bindkey", L"", key_raw, 64, path);
    GetPrivateProfileStringW(L"device", L"name", L"小米温湿度计", name_raw, 64, path);

    DeviceConfig nc;
    if (name_raw[0] != L'\0') wcsncpy_s(nc.name, name_raw, _TRUNCATE);
    uint64_t addr = 0;
    uint8_t key[16] = {};
    wchar_t norm_mac[32] = L"";
    wchar_t norm_key[40] = L"";
    if (ParseMacString(mac_raw, addr, norm_mac, 32) &&
        ParseHexKey(key_raw, key, norm_key, 40)) {
        nc.valid = true;
        nc.mac_addr = addr;
        memcpy(nc.bindkey, key, 16);
        wcscpy_s(nc.mac_str, norm_mac);
        wcscpy_s(nc.key_str, norm_key);
    } else {
        wcsncpy_s(nc.mac_str, mac_raw, _TRUNCATE);
        wcsncpy_s(nc.key_str, key_raw, _TRUNCATE);
    }

    AcquireSRWLockExclusive(&g_lock);
    bool changed = (g_cfg.valid != nc.valid || g_cfg.mac_addr != nc.mac_addr ||
                    memcmp(g_cfg.bindkey, nc.bindkey, 16) != 0);
    g_cfg = nc;
    if (changed) {
        g_state = SensorState{};
        g_cfg_gen.fetch_add(1);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

static void SaveSettings(const DeviceConfig& nc) {
    if (g_config_dir[0] == L'\0') return;
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%ls\\%ls", g_config_dir, INI_FILE);
    WritePrivateProfileStringW(L"device", L"name", nc.name, path);
    WritePrivateProfileStringW(L"device", L"mac", nc.mac_str, path);
    WritePrivateProfileStringW(L"device", L"bindkey", nc.key_str, path);
}

// ── 选项设置对话框 (纯 Win32 动态模板, 无资源文件依赖) ───────────────────────
static const wchar_t* const DLG_TITLE = L"小米温湿度计 设置";
static const int IDC_EDIT_NAME = 1001;
static const int IDC_EDIT_MAC  = 1002;
static const int IDC_EDIT_KEY  = 1003;

static INT_PTR CALLBACK OptDlgProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        DeviceConfig cur;
        AcquireSRWLockShared(&g_lock);
        cur = g_cfg;
        ReleaseSRWLockShared(&g_lock);

        CreateWindowW(L"STATIC", L"设备名称:", WS_CHILD | WS_VISIBLE,
                      12, 14, 90, 18, dlg, nullptr, g_self, nullptr);
        CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", cur.name,
                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                        108, 12, 230, 22, dlg, (HMENU)(INT_PTR)IDC_EDIT_NAME, g_self, nullptr);

        CreateWindowW(L"STATIC", L"蓝牙 MAC:", WS_CHILD | WS_VISIBLE,
                      12, 44, 90, 18, dlg, nullptr, g_self, nullptr);
        CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", cur.mac_str,
                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                        108, 42, 230, 22, dlg, (HMENU)(INT_PTR)IDC_EDIT_MAC, g_self, nullptr);

        CreateWindowW(L"STATIC", L"Bindkey (32位):", WS_CHILD | WS_VISIBLE,
                      12, 74, 96, 18, dlg, nullptr, g_self, nullptr);
        CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", cur.key_str,
                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                        108, 72, 230, 22, dlg, (HMENU)(INT_PTR)IDC_EDIT_KEY, g_self, nullptr);

        CreateWindowW(L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                      196, 108, 66, 24, dlg, (HMENU)IDOK, g_self, nullptr);
        CreateWindowW(L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      272, 108, 66, 24, dlg, (HMENU)IDCANCEL, g_self, nullptr);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            wchar_t name_buf[64] = L"";
            wchar_t mac_buf[64] = L"";
            wchar_t key_buf[64] = L"";
            GetDlgItemTextW(dlg, IDC_EDIT_NAME, name_buf, 64);
            GetDlgItemTextW(dlg, IDC_EDIT_MAC, mac_buf, 64);
            GetDlgItemTextW(dlg, IDC_EDIT_KEY, key_buf, 64);

            DeviceConfig nc;
            wcsncpy_s(nc.name, name_buf[0] ? name_buf : L"小米温湿度计", _TRUNCATE);
            if (!ParseMacString(mac_buf, nc.mac_addr, nc.mac_str, 32)) {
                MessageBoxW(dlg, L"MAC 地址格式无效 (示例: A4:C1:38:05:F9:9E)", DLG_TITLE, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            if (!ParseHexKey(key_buf, nc.bindkey, nc.key_str, 40)) {
                MessageBoxW(dlg, L"Bindkey 必须是 32 位十六进制字符 (16 字节)", DLG_TITLE, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            nc.valid = true;

            AcquireSRWLockExclusive(&g_lock);
            bool changed = (g_cfg.valid != nc.valid || g_cfg.mac_addr != nc.mac_addr ||
                            memcmp(g_cfg.bindkey, nc.bindkey, 16) != 0);
            g_cfg = nc;
            if (changed) {
                g_state = SensorState{};
                g_cfg_gen.fetch_add(1);
            }
            ReleaseSRWLockExclusive(&g_lock);
            SaveSettings(nc);
            EndDialog(dlg, IDOK);
        } else if (LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, IDCANCEL);
        }
        return TRUE;
    default:
        return FALSE;
    }
}

static ITMPlugin::OptionReturn ShowConfigDialog(void* h_parent) {
    struct { DLGTEMPLATE tpl; WORD extra[48]; } mem = {};
    mem.tpl.style = WS_POPUP | WS_CAPTION | DS_MODALFRAME | DS_CENTER;
    mem.tpl.cdit = 0;
    mem.tpl.cx = 236;
    mem.tpl.cy = 94;
    LPWORD p = mem.extra;
    *p++ = 0;
    *p++ = 0;
    const wchar_t* t = DLG_TITLE;
    while (*t) *p++ = (WORD)*t++;
    *p++ = 0;
    INT_PTR r = DialogBoxIndirectParamW(g_self, &mem.tpl, (HWND)h_parent, OptDlgProc, 0);
    return r == IDOK ? ITMPlugin::OR_OPTION_CHANGED : ITMPlugin::OR_OPTION_UNCHANGED;
}

// ── Windows CNG AES-128-CCM 解密 (4 字节 MIC, 12 字节 Nonce, AAD = 0x11) ──────
static bool DecryptAesCcm(const uint8_t key[16], const uint8_t nonce[12],
                          const uint8_t* cipher, size_t clen,
                          const uint8_t tag[4], uint8_t* plain) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    bool ok = false;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0)
        return false;
    if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                          (PUCHAR)BCRYPT_CHAIN_MODE_CCM,
                          sizeof(BCRYPT_CHAIN_MODE_CCM), 0) == 0 &&
        BCryptGenerateSymmetricKey(hAlg, &hKey, nullptr, 0,
                                   (PUCHAR)key, 16, 0) == 0) {
        uint8_t aad[1] = { 0x11 };
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth;
        BCRYPT_INIT_AUTH_MODE_INFO(auth);
        auth.pbNonce = (PUCHAR)nonce;
        auth.cbNonce = 12;
        auth.pbAuthData = aad;
        auth.cbAuthData = 1;
        auth.pbTag = (PUCHAR)tag;
        auth.cbTag = 4;

        ULONG out_len = 0;
        NTSTATUS st = BCryptDecrypt(hKey, (PUCHAR)cipher, (ULONG)clen, &auth,
                                    nullptr, 0, plain, (ULONG)clen, &out_len, 0);
        ok = (st == 0 && out_len == clen);
    }
    if (hKey) BCryptDestroyKey(hKey);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

// ── MiBeacon v5 负载解析与状态更新 ──────────────────────────────────────────
static void ProcessMiBeacon(uint64_t addr, int16_t rssi, const uint8_t* d, size_t dlen) {
    if (dlen < 5) return;

    DeviceConfig cfg;
    uint32_t gen_before = g_cfg_gen.load();
    AcquireSRWLockShared(&g_lock);
    cfg = g_cfg;
    ReleaseSRWLockShared(&g_lock);

    if (!cfg.valid || addr != cfg.mac_addr) return;

    const uint16_t frame_ctrl = (uint16_t)(d[0] | (d[1] << 8));
    const uint8_t pid[2] = { d[2], d[3] };
    const uint8_t frame_cnt = d[4];
    const bool is_encrypted = (frame_ctrl & 0x0008) != 0;
    const bool has_mac      = (frame_ctrl & 0x0010) != 0;
    const bool has_cap      = (frame_ctrl & 0x0020) != 0;
    const bool has_obj      = (frame_ctrl & 0x0040) != 0;

    size_t pos = 5;
    uint8_t mac_rev[6] = {};
    if (has_mac) {
        if (dlen < pos + 6) return;
        memcpy(mac_rev, d + pos, 6);
        pos += 6;
    } else {
        for (int i = 0; i < 6; ++i)
            mac_rev[i] = (uint8_t)((addr >> (8 * i)) & 0xFF);
    }

    if (has_cap) {
        if (dlen < pos + 1) return;
        uint8_t cap = d[pos++];
        if (cap & 0x20) {
            if (dlen < pos + 2) return;
            pos += 2;
        }
    }

    const ULONGLONG now = GetTickCount64();

    if (!has_obj || pos >= dlen) {
        // 心跳帧 (例如 0x5830): 更新在线状态与信号强度
        AcquireSRWLockExclusive(&g_lock);
        if (g_cfg_gen.load() == gen_before) {
            g_state.has_seen = true;
            g_state.rssi = rssi;
            g_state.last_seen_tick = now;
        }
        ReleaseSRWLockExclusive(&g_lock);
        return;
    }

    const uint8_t* payload = d + pos;
    const size_t plen = dlen - pos;
    uint8_t plain_buf[64] = {};
    const uint8_t* plain = nullptr;
    size_t plain_len = 0;

    if (is_encrypted) {
        if (plen < 8 || plen - 7 > sizeof(plain_buf)) return;
        const size_t clen = plen - 7;
        uint8_t nonce[12] = {};
        memcpy(nonce, mac_rev, 6);
        nonce[6] = pid[0];
        nonce[7] = pid[1];
        nonce[8] = frame_cnt;
        memcpy(nonce + 9, payload + clen, 3);  // ext_cnt

        if (!DecryptAesCcm(cfg.bindkey, nonce, payload, clen, payload + clen + 3, plain_buf)) {
            AcquireSRWLockExclusive(&g_lock);
            if (g_cfg_gen.load() == gen_before) {
                g_state.has_seen = true;
                g_state.rssi = rssi;
                g_state.last_seen_tick = now;
                g_state.decrypt_err = true;
            }
            ReleaseSRWLockExclusive(&g_lock);
            return;
        }
        plain = plain_buf;
        plain_len = clen;
    } else {
        plain = payload;
        plain_len = plen;
    }

    bool got_t = false, got_h = false, got_b = false;
    int t_x10 = 0, h_x10 = 0, batt = 0;

    size_t i = 0;
    while (i + 3 <= plain_len) {
        uint16_t obj_id = (uint16_t)(plain[i] | (plain[i + 1] << 8));
        uint8_t vlen = plain[i + 2];
        if (i + 3 + vlen > plain_len) break;
        const uint8_t* val = plain + i + 3;
        i += 3 + vlen;

        if (obj_id == 0x1004 && vlen == 2) {
            t_x10 = (int16_t)(val[0] | (val[1] << 8));
            got_t = true;
        } else if (obj_id == 0x1006 && vlen == 2) {
            h_x10 = (uint16_t)(val[0] | (val[1] << 8));
            got_h = true;
        } else if (obj_id == 0x100D && vlen == 4) {
            t_x10 = (int16_t)(val[0] | (val[1] << 8));
            h_x10 = (uint16_t)(val[2] | (val[3] << 8));
            got_t = true;
            got_h = true;
        } else if (obj_id == 0x100A && vlen == 1) {
            batt = val[0];
            if (batt > 100) batt = 100;
            got_b = true;
        }
    }

    AcquireSRWLockExclusive(&g_lock);
    if (g_cfg_gen.load() == gen_before) {
        g_state.has_seen = true;
        g_state.decrypt_err = false;
        g_state.rssi = rssi;
        g_state.last_seen_tick = now;
        if (got_t) { g_state.has_temp = true; g_state.temp_x10 = t_x10; }
        if (got_h) { g_state.has_humi = true; g_state.humi_x10 = h_x10; }
        if (got_b) { g_state.has_batt = true; g_state.battery = batt; }
        if (got_t || got_h || got_b) g_state.last_data_tick = now;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// ── 后台 BLE 监听线程 (WinRT BluetoothLEAdvertisementWatcher) ────────────────
static DWORD WINAPI WorkerProc(LPVOID) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    {
        BluetoothLEAdvertisementWatcher watcher;
        watcher.ScanningMode(BluetoothLEScanningMode::Passive);

        auto token = watcher.Received([](BluetoothLEAdvertisementWatcher const&,
                                         BluetoothLEAdvertisementReceivedEventArgs const& args) {
            uint64_t addr = args.BluetoothAddress();
            int16_t rssi = args.RawSignalStrengthInDBm();
            for (auto const& sec : args.Advertisement().DataSections()) {
                if (sec.DataType() != 0x16) continue;
                auto buf = sec.Data();
                uint32_t len = buf.Length();
                const uint8_t* raw = buf.data();
                if (len >= 7 && raw[0] == 0x95 && raw[1] == 0xFE) {
                    ProcessMiBeacon(addr, rssi, raw + 2, len - 2);
                }
            }
        });

        try {
            watcher.Start();
            WaitForSingleObject(g_stop_event, INFINITE);
            watcher.Stop();
        } catch (...) {
            // 若系统蓝牙被关闭等异常, 保持线程可响应退出
            WaitForSingleObject(g_stop_event, INFINITE);
        }
        watcher.Received(token);
    }
    winrt::uninit_apartment();
    return 0;
}

// ── 文本格式化辅助 ──────────────────────────────────────────────────────────
static void FormatTemp(int x10, bool space, wchar_t* out, size_t cap) {
    int abs_v = x10 < 0 ? -x10 : x10;
    swprintf_s(out, cap, L"%ls%d.%d%ls°C",
               x10 < 0 ? L"-" : L"", abs_v / 10, abs_v % 10,
               space ? L" " : L"");
}

static void FormatHumi(int x10, bool space, wchar_t* out, size_t cap) {
    swprintf_s(out, cap, L"%d.%d%ls%%",
               x10 / 10, x10 % 10, space ? L" " : L"");
}

// ── IPluginItem 实现 (提供 4 个可独立勾选的显示项) ──────────────────────────
class CTempHumiItem : public IPluginItem {
public:
    const wchar_t* GetItemName() const override { return L"温湿度(合并)"; }
    const wchar_t* GetItemId() const override { return L"mi_thermometer_th"; }
    const wchar_t* GetItemLableText() const override { return L"室温: "; }
    const wchar_t* GetItemValueText() const override {
        AcquireSRWLockShared(&g_lock);
        SensorState st = g_state;
        ReleaseSRWLockShared(&g_lock);

        if (!st.has_temp && !st.has_humi) {
            wcscpy_s(g_buf_th, L"--");
            return g_buf_th;
        }
        wchar_t t_str[16] = L"--°C";
        wchar_t h_str[16] = L"--%";
        if (st.has_temp) FormatTemp(st.temp_x10, false, t_str, 16);
        if (st.has_humi) FormatHumi(st.humi_x10, false, h_str, 16);
        swprintf_s(g_buf_th, L"%ls %ls", t_str, h_str);
        return g_buf_th;
    }
    const wchar_t* GetItemValueSampleText() const override { return L"26.8°C 55.0%"; }
};

class CTempItem : public IPluginItem {
public:
    const wchar_t* GetItemName() const override { return L"室温"; }
    const wchar_t* GetItemId() const override { return L"mi_thermometer_temp"; }
    const wchar_t* GetItemLableText() const override { return L"温度: "; }
    const wchar_t* GetItemValueText() const override {
        const bool space = g_draw_taskbar ? g_space_taskbar.load() : g_space_main.load();
        AcquireSRWLockShared(&g_lock);
        SensorState st = g_state;
        ReleaseSRWLockShared(&g_lock);
        if (!st.has_temp) {
            wcscpy_s(g_buf_temp, L"--");
        } else {
            FormatTemp(st.temp_x10, space, g_buf_temp, 24);
        }
        return g_buf_temp;
    }
    const wchar_t* GetItemValueSampleText() const override {
        swprintf_s(g_sample_temp, L"26.8%ls°C", g_space_taskbar.load() ? L" " : L"");
        return g_sample_temp;
    }
};

class CHumiItem : public IPluginItem {
public:
    const wchar_t* GetItemName() const override { return L"湿度"; }
    const wchar_t* GetItemId() const override { return L"mi_thermometer_humi"; }
    const wchar_t* GetItemLableText() const override { return L"湿度: "; }
    const wchar_t* GetItemValueText() const override {
        const bool space = g_draw_taskbar ? g_space_taskbar.load() : g_space_main.load();
        AcquireSRWLockShared(&g_lock);
        SensorState st = g_state;
        ReleaseSRWLockShared(&g_lock);
        if (!st.has_humi) {
            wcscpy_s(g_buf_humi, L"--");
        } else {
            FormatHumi(st.humi_x10, space, g_buf_humi, 24);
        }
        return g_buf_humi;
    }
    const wchar_t* GetItemValueSampleText() const override {
        swprintf_s(g_sample_humi, L"55.0%ls%%", g_space_taskbar.load() ? L" " : L"");
        return g_sample_humi;
    }
    int IsDrawResourceUsageGraph() const override { return 1; }
    float GetResourceUsageGraphValue() const override {
        AcquireSRWLockShared(&g_lock);
        float v = g_state.has_humi ? (g_state.humi_x10 / 1000.0f) : 0.0f;
        ReleaseSRWLockShared(&g_lock);
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        return v;
    }
};

class CBattItem : public IPluginItem {
public:
    const wchar_t* GetItemName() const override { return L"温度计电量"; }
    const wchar_t* GetItemId() const override { return L"mi_thermometer_batt"; }
    const wchar_t* GetItemLableText() const override { return L"电量: "; }
    const wchar_t* GetItemValueText() const override {
        const bool space = g_draw_taskbar ? g_space_taskbar.load() : g_space_main.load();
        AcquireSRWLockShared(&g_lock);
        SensorState st = g_state;
        ReleaseSRWLockShared(&g_lock);
        if (!st.has_batt) {
            wcscpy_s(g_buf_batt, L"--");
        } else {
            swprintf_s(g_buf_batt, L"%d%ls%%", st.battery, space ? L" " : L"");
        }
        return g_buf_batt;
    }
    const wchar_t* GetItemValueSampleText() const override {
        swprintf_s(g_sample_batt, L"100%ls%%", g_space_taskbar.load() ? L" " : L"");
        return g_sample_batt;
    }
    int IsDrawResourceUsageGraph() const override { return 1; }
    float GetResourceUsageGraphValue() const override {
        AcquireSRWLockShared(&g_lock);
        float v = g_state.has_batt ? (g_state.battery / 100.0f) : 0.0f;
        ReleaseSRWLockShared(&g_lock);
        return v;
    }
};

// ── ITMPlugin 实现 ──────────────────────────────────────────────────────────
class CMiThermometerPlugin : public ITMPlugin {
public:
    IPluginItem* GetItem(int index) override {
        switch (index) {
        case 0: return &m_th;
        case 1: return &m_temp;
        case 2: return &m_humi;
        case 3: return &m_batt;
        default: return nullptr;
        }
    }

    void DataRequired() override {}

    OptionReturn ShowOptionsDialog(void* hParent) override {
        return ShowConfigDialog(hParent);
    }

    const wchar_t* GetInfo(PluginInfoIndex index) override {
        switch (index) {
        case TMI_NAME:        return L"小米温湿度计 (MiBeacon)";
        case TMI_DESCRIPTION: return L"被动监听小米温湿度计 (LYWSD03MMC 等) 加密 BLE 广播并本地解密显示温湿度与电量, 无需刷固件。";
        case TMI_AUTHOR:      return L"haukuen";
        case TMI_COPYRIGHT:   return L"MIT";
        case TMI_VERSION:     return L"1.0";
        case TMI_URL:         return L"https://github.com/haukuen/TrafficMonitor-Plugin";
        default:              return L"";
        }
    }

    const wchar_t* GetTooltipInfo() override {
        DeviceConfig cfg;
        SensorState st;
        AcquireSRWLockShared(&g_lock);
        cfg = g_cfg;
        st = g_state;
        ReleaseSRWLockShared(&g_lock);

        if (!cfg.valid) {
            swprintf_s(g_tooltip, L"小米温湿度计\r\n未配置 MAC 或 Bindkey, 请在插件选项中设置");
            return g_tooltip;
        }
        if (!st.has_seen) {
            swprintf_s(g_tooltip, L"%ls (%ls)\r\n正在等待蓝牙广播...", cfg.name, cfg.mac_str);
            return g_tooltip;
        }
        const ULONGLONG now = GetTickCount64();
        const unsigned long seen_sec = (unsigned long)((now - st.last_seen_tick) / 1000ULL);
        if (st.decrypt_err) {
            swprintf_s(g_tooltip, L"%ls (%ls)\r\n收到广播 (RSSI %d dBm), 但解密失败, 请核对 Bindkey",
                       cfg.name, cfg.mac_str, st.rssi);
            return g_tooltip;
        }

        wchar_t t_str[16] = L"--";
        wchar_t h_str[16] = L"--";
        wchar_t b_str[16] = L"--";
        if (st.has_temp) FormatTemp(st.temp_x10, true, t_str, 16);
        if (st.has_humi) FormatHumi(st.humi_x10, true, h_str, 16);
        if (st.has_batt) swprintf_s(b_str, L"%d %%", st.battery);

        if (st.has_temp || st.has_humi || st.has_batt) {
            const unsigned long data_sec = (unsigned long)((now - st.last_data_tick) / 1000ULL);
            swprintf_s(g_tooltip, L"%ls (%ls)\r\n温度 %ls · 湿度 %ls\r\n电量 %ls · RSSI %d dBm · %lu 秒前更新",
                       cfg.name, cfg.mac_str, t_str, h_str, b_str, st.rssi, data_sec);
        } else {
            swprintf_s(g_tooltip, L"%ls (%ls)\r\n已收到心跳 (RSSI %d dBm, %lu 秒前), 等待温湿度数据帧...",
                       cfg.name, cfg.mac_str, st.rssi, seen_sec);
        }
        return g_tooltip;
    }

    void OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data) override {
        switch (index) {
        case EI_TASKBAR_WND_SPERATE_WITH_SPACE:
            g_space_taskbar = wcscmp(data, L"1") == 0;
            break;
        case EI_MAIN_WND_SPERATE_WITH_SPACE:
            g_space_main = wcscmp(data, L"1") == 0;
            break;
        case EI_DRAW_TASKBAR_WND:
            g_draw_taskbar = wcscmp(data, L"1") == 0;
            break;
        case EI_CONFIG_DIR: {
            wcsncpy_s(g_config_dir, data, _TRUNCATE);
            size_t n = wcslen(g_config_dir);
            while (n > 0 && (g_config_dir[n - 1] == L'\\' || g_config_dir[n - 1] == L'/'))
                g_config_dir[--n] = L'\0';
            LoadSettings();
            break;
        }
        default:
            break;
        }
    }

    void OnInitialize(ITrafficMonitor* /*pApp*/) override {
        LoadSettings();
        StartWorker();
    }

private:
    void StartWorker() {
        if (g_running.exchange(true)) return;
        g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ResetEvent(g_stop_event);
        g_thread = CreateThread(nullptr, 0, WorkerProc, nullptr, 0, nullptr);
        if (g_thread == nullptr) g_running = false;
    }

    CTempHumiItem m_th;
    CTempItem m_temp;
    CHumiItem m_humi;
    CBattItem m_batt;
};

static CMiThermometerPlugin g_plugin;

extern "C" __declspec(dllexport) ITMPlugin* TMPluginGetInstance() {
    return &g_plugin;
}

static void StopWorker() {
    if (!g_running.exchange(false)) return;
    if (g_stop_event) SetEvent(g_stop_event);
    if (g_thread) {
        if (WaitForSingleObject(g_thread, 5000) != WAIT_OBJECT_0) {
            TerminateThread(g_thread, 0);
        }
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
    if (g_stop_event) { CloseHandle(g_stop_event); g_stop_event = nullptr; }
}

BOOL APIENTRY DllMain(HMODULE h_module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h_module;
        DisableThreadLibraryCalls(h_module);
    } else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
        StopWorker();
    }
    return TRUE;
}
