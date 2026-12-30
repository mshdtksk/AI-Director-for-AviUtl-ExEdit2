//----------------------------------------------------------------------------------
//	AI Director : 自然文で動画編集を指示出来る汎用プラグイン for AviUtl ExEdit2
//----------------------------------------------------------------------------------
#include <windows.h>
#include <commctrl.h>
#include <wincrypt.h>
#include <commdlg.h>
#include <shobjidl.h>
#include <functional>
#include <wrl/client.h>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

#include <aviutl2_sdk/plugin2.h>
#include <aviutl2_sdk/logger2.h>
#include <aviutl2_sdk/config2.h>

#include <mutex>
#include "host_tools.h"
#include "llm.h"
#include "media.h"
#include "catalog.h"
#include "audio.h"
#include "prompt.h"
#include "util.h"

#define PLUGIN_NAME L"AI Director"
#define EXPORT EXTERN_C __declspec(dllexport)

namespace {

enum {
	IDC_PROMPT = 1001,
	IDC_RUN,
	IDC_STOP,
	IDC_NEW,
	IDC_SETTINGS,
	IDC_REFERENCE,
	IDC_MATERIALS,
	IDC_MUSIC,
	IDC_LOG,
	IDC_KEY = 1101,
	IDC_MODEL,
	IDC_EFFORT,
	IDC_PROVIDER,
	IDC_KEY_HELP,
	IDC_REGION,
	IDC_WORKSPACE,
};

// ワーカースレッドからメインスレッドへの通知
const UINT WM_APP_LOG = WM_APP + 1;		// lparam: new std::wstring
const UINT WM_APP_TOOL = WM_APP + 2;	// lparam: new std::shared_ptr<ToolCall>
const UINT WM_APP_DONE = WM_APP + 3;
const UINT_PTR TIMER_SELFTEST = 1;

// メインスレッドで実行してもらう処理
struct MainThreadCall {
	std::function<void()> work;
	HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	~MainThreadCall() { CloseHandle(done); }
};

// シーンの描画結果の受け取り
struct RenderResult {
	std::string jpeg;	// base64
	int max_side = 768;
	HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	~RenderResult() { CloseHandle(done); }
};

EDIT_HANDLE* g_edit = nullptr;
LOG_HANDLE* g_logger = nullptr;
CONFIG_HANDLE* g_config = nullptr;
HINSTANCE g_instance = nullptr;

HWND g_window = nullptr;
HWND g_prompt = nullptr, g_log = nullptr;
HWND g_run = nullptr, g_stop = nullptr, g_new = nullptr, g_settings = nullptr, g_reference = nullptr, g_materials = nullptr, g_music = nullptr;
HFONT g_font = nullptr;
HBRUSH g_background_brush = nullptr, g_edit_brush = nullptr;
COLORREF g_background = RGB(0x20, 0x20, 0x20), g_edit_background = RGB(0x30, 0x30, 0x30), g_text = RGB(0xff, 0xff, 0xff);
COLORREF g_button = RGB(0x60, 0x60, 0x60), g_button_press = RGB(0xa0, 0xa0, 0xa0), g_button_disable = RGB(0x48, 0x48, 0x48);
COLORREF g_text_disable = RGB(0x90, 0x90, 0x90), g_border = RGB(0x90, 0x90, 0x90);
WNDPROC g_prompt_proc = nullptr;

Agent g_agent;
std::atomic<bool> g_cancel_flag{ false };	// 動画解析などの長い処理を止める為の中止フラグ
std::thread g_worker;
bool g_running = false;
json g_messages = json::array();	// 会話履歴 (ワーカー実行中はワーカーだけが触る)
std::string g_selftest_path;

LPCWSTR tr(LPCWSTR text) {
	return g_config ? g_config->translate(g_config, text) : text;
}

//----------------------------------------------------------------------------
// 設定の保存 (アプリケーションデータフォルダのAIDirector.ini)
//----------------------------------------------------------------------------
std::wstring settings_path() {
	std::wstring folder = g_config && g_config->app_data_path ? g_config->app_data_path : L"";
	if (!folder.empty() && folder.back() != L'\\' && folder.back() != L'/') folder += L'\\';
	return folder + L"AIDirector.ini";
}

std::wstring read_setting(LPCWSTR key, LPCWSTR fallback) {
	wchar_t buffer[4096];
	GetPrivateProfileStringW(L"AIDirector", key, fallback, buffer, 4096, settings_path().c_str());
	return buffer;
}

void write_setting(LPCWSTR key, const std::wstring& value) {
	WritePrivateProfileStringW(L"AIDirector", key, value.c_str(), settings_path().c_str());
}

// APIキーはWindowsのユーザーアカウントに紐付けて暗号化して保存する (DPAPI)
std::wstring protect(const std::string& plain) {
	if (plain.empty()) return {};
	DATA_BLOB in{ (DWORD)plain.size(), (BYTE*)plain.data() }, out{};
	if (!CryptProtectData(&in, L"AIDirector", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
	std::wstring hex;
	static const wchar_t digits[] = L"0123456789abcdef";
	for (DWORD i = 0; i < out.cbData; i++) {
		hex += digits[out.pbData[i] >> 4];
		hex += digits[out.pbData[i] & 15];
	}
	LocalFree(out.pbData);
	return hex;
}

std::string unprotect(const std::wstring& hex) {
	if (hex.empty() || hex.size() % 2) return {};
	std::string bytes;
	for (size_t i = 0; i < hex.size(); i += 2) {
		bytes += (char)wcstoul(hex.substr(i, 2).c_str(), nullptr, 16);
	}
	DATA_BLOB in{ (DWORD)bytes.size(), (BYTE*)bytes.data() }, out{};
	if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
	std::string plain((char*)out.pbData, out.cbData);
	LocalFree(out.pbData);
	return plain;
}

// 貼り付け時に紛れ込みやすい前後の空白・改行・引用符を取り除く
std::string trim_key(std::string key) {
	const char* junk = " \t\r\n\"'";
	size_t first = key.find_first_not_of(junk);
	if (first == std::string::npos) return {};
	size_t last = key.find_last_not_of(junk);
	return key.substr(first, last - first + 1);
}

std::string environment_variable(LPCWSTR name) {
	wchar_t buffer[2048];
	DWORD length = GetEnvironmentVariableW(name, buffer, 2048);
	return length > 0 && length < 2048 ? to_utf8(buffer, (int)length) : std::string();
}

// Anthropic CLIでサインイン済みの場合はそのアクセストークンを使う
std::string token_from_ant_cli() {
	SECURITY_ATTRIBUTES security{ sizeof(security), nullptr, TRUE };
	HANDLE read = nullptr, write = nullptr;
	if (!CreatePipe(&read, &write, &security, 0)) return {};
	SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdOutput = write;
	PROCESS_INFORMATION process{};
	wchar_t command[] = L"cmd.exe /c ant auth print-credentials --access-token";
	std::string output;
	if (CreateProcessW(nullptr, command, nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
		CloseHandle(write);
		write = nullptr;
		char buffer[1024];
		DWORD size = 0;
		while (ReadFile(read, buffer, sizeof(buffer), &size, nullptr) && size > 0) output.append(buffer, size);
		WaitForSingleObject(process.hProcess, 10000);
		DWORD code = 1;
		GetExitCodeProcess(process.hProcess, &code);
		CloseHandle(process.hProcess);
		CloseHandle(process.hThread);
		if (code != 0) output.clear();
	}
	if (write) CloseHandle(write);
	CloseHandle(read);
	while (!output.empty() && isspace((unsigned char)output.back())) output.pop_back();
	return output;
}

std::wstring setting_or_env(LPCWSTR key, LPCWSTR env) {
	std::wstring value = read_setting(key, L"");
	return value.empty() ? to_wide(trim_key(environment_variable(env))) : value;
}

// 設定・環境変数からAPIの接続情報を組み立てる。足りないものがある場合は、ユーザーへの案内文を返す (成功時は空)
std::wstring load_llm_config(LlmConfig& config) {
	config.model = to_utf8(read_setting(L"model", L"claude-opus-5-5"));
	config.effort = to_utf8(read_setting(L"effort", L"medium"));
	config.provider = to_utf8(read_setting(L"provider", L"anthropic"));

	if (config.provider == "aws") {
		// Claude Platform on AWS : AWSコンソールで発行したAPIキー + リージョン + ワークスペースID
		config.api_key = trim_key(unprotect(read_setting(L"aws_api_key", L"")));
		config.key_source = "「設定」に保存したAWSのキー";
		if (config.api_key.empty()) {
			config.api_key = trim_key(environment_variable(L"ANTHROPIC_AWS_API_KEY"));
			config.key_source = "環境変数 ANTHROPIC_AWS_API_KEY";
		}
		std::string region = to_utf8(setting_or_env(L"aws_region", L"AWS_REGION"));
		config.workspace_id = to_utf8(setting_or_env(L"aws_workspace_id", L"ANTHROPIC_AWS_WORKSPACE_ID"));
		if (config.api_key.empty()) return tr(L"AWSのAPIキーが設定されていません。「設定」から、AWSコンソールの「Claude Platform on AWS → API keys」で発行したキーを入力してください。");
		if (region.empty() || region.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos) {
			return tr(L"AWSリージョンが正しく設定されていません。「設定」で us-west-2 のような形式で入力してください。");
		}
		if (config.workspace_id.empty()) return tr(L"ワークスペースIDが設定されていません。「設定」で wrkspc_… で始まるIDを入力してください。");
		config.base_url = to_utf8(read_setting(L"aws_base_url", L""));
		if (config.base_url.empty()) config.base_url = "https://aws-external-anthropic." + region + ".api.aws";
		// サーバー側フォールバックはClaude Platform on AWSでの対応が確認されていない為、送らない
		config.fallbacks = false;
		return {};
	}

	config.provider = "anthropic";
	config.base_url = to_utf8(read_setting(L"base_url", L"https://api.anthropic.com"));
	config.fallbacks = read_setting(L"fallbacks", L"1") != L"0";
	config.api_key = trim_key(unprotect(read_setting(L"api_key", L"")));
	config.key_source = "「設定」に保存したキー";
	if (config.api_key.empty()) {
		config.api_key = trim_key(environment_variable(L"ANTHROPIC_API_KEY"));
		config.key_source = "環境変数 ANTHROPIC_API_KEY";
	}
	if (config.api_key.empty()) {
		config.auth_token = trim_key(environment_variable(L"ANTHROPIC_AUTH_TOKEN"));
		config.key_source = "環境変数 ANTHROPIC_AUTH_TOKEN";
	}
	if (config.api_key.empty() && config.auth_token.empty()) {
		config.auth_token = token_from_ant_cli();
		config.key_source = "Anthropic CLI のサインイン";
	}
	if (config.api_key.empty() && config.auth_token.empty()) {
		return tr(L"APIキーが設定されていません。「設定」ボタンからAPIキーを入力してください。");
	}
	return {};
}

//----------------------------------------------------------------------------
// ログ欄
//----------------------------------------------------------------------------
// うまく行かなかった時に後から経過を確認出来るよう、ログをファイルにも残す (設定ファイルと同じ場所の AIDirector.log)
void write_log_file(const std::wstring& text) {
	std::wstring path = settings_path();
	size_t dot = path.find_last_of(L'.');
	if (dot == std::wstring::npos) return;
	path = path.substr(0, dot) + L".log";
	// 大きくなり過ぎたら作り直す
	WIN32_FILE_ATTRIBUTE_DATA data{};
	bool reset = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) && (data.nFileSizeHigh > 0 || data.nFileSizeLow > 2 * 1024 * 1024);
	std::ofstream file(path, reset ? std::ios::binary | std::ios::trunc : std::ios::binary | std::ios::app);
	if (!file) return;
	SYSTEMTIME now;
	GetLocalTime(&now);
	char stamp[40];
	snprintf(stamp, sizeof(stamp), "[%04d-%02d-%02d %02d:%02d:%02d] ", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
	file << stamp << to_utf8(text) << "\r\n";
}

void append_log(const std::wstring& text) {
	write_log_file(text);
	if (!g_log) return;
	std::wstring line;
	for (wchar_t c : text) {
		if (c == L'\n') line += L"\r\n";
		else if (c != L'\r') line += c;
	}
	line += L"\r\n";
	int length = GetWindowTextLengthW(g_log);
	if (length > 200000) {
		// 古いログを捨てる
		SendMessageW(g_log, EM_SETSEL, 0, 100000);
		SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)L"");
		length = GetWindowTextLengthW(g_log);
	}
	SendMessageW(g_log, EM_SETSEL, length, length);
	SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)line.c_str());
	SendMessageW(g_log, EM_SCROLLCARET, 0, 0);
}

void post_log(const std::string& text) {
	PostMessageW(g_window, WM_APP_LOG, 0, (LPARAM)new std::wstring(to_wide(text)));
}

void set_running(bool running) {
	g_running = running;
	EnableWindow(g_run, !running);
	EnableWindow(g_new, !running);
	EnableWindow(g_settings, !running);
	EnableWindow(g_stop, running);
	EnableWindow(g_reference, !running);
	EnableWindow(g_materials, !running);
	EnableWindow(g_music, !running);
	for (HWND button : { g_run, g_stop, g_reference, g_materials, g_music, g_new, g_settings }) InvalidateRect(button, nullptr, TRUE);
}

//----------------------------------------------------------------------------
// 設定ダイアログ
//----------------------------------------------------------------------------
struct SettingsDialog {
	HWND window = nullptr, provider = nullptr, key = nullptr, key_help = nullptr;
	HWND region = nullptr, workspace = nullptr, model = nullptr, effort = nullptr;
	bool closed = false;
};

bool is_aws_selected(const SettingsDialog& dialog) {
	return SendMessageW(dialog.provider, CB_GETCURSEL, 0, 0) == 1;
}

// 接続先の選択に合わせて、キー欄の説明とAWS用の項目の有効・無効を切り替える
void update_provider_fields(SettingsDialog& dialog) {
	bool aws = is_aws_selected(dialog);
	bool has_key = !read_setting(aws ? L"aws_api_key" : L"api_key", L"").empty();
	SendMessageW(dialog.key, EM_SETCUEBANNER, TRUE, (LPARAM)(has_key ? tr(L"(保存済み。変更する時だけ入力)") : aws ? tr(L"AWSコンソールで発行したAPIキー") : L"sk-ant-api..."));
	SetWindowTextW(dialog.key_help, aws
		? tr(L"AWSコンソールの「Claude Platform on AWS → API keys」で発行したキーを入力します。空欄の場合は環境変数 ANTHROPIC_AWS_API_KEY を使います。")
		: tr(L"Claude Console (platform.claude.com) で発行したキーを入力します。空欄の場合は環境変数 ANTHROPIC_API_KEY を使います。"));
	EnableWindow(dialog.region, aws);
	EnableWindow(dialog.workspace, aws);
}

std::wstring control_text(HWND control) {
	wchar_t buffer[1024];
	GetWindowTextW(control, buffer, 1024);
	return to_wide(trim_key(to_utf8(buffer)));
}

// 入力内容を確認して保存する。保存した場合はtrue
bool save_settings(HWND hwnd, SettingsDialog& dialog) {
	bool aws = is_aws_selected(dialog);
	std::string key = to_utf8(control_text(dialog.key));
	std::wstring region = control_text(dialog.region), workspace = control_text(dialog.workspace);
	LPCWSTR title = tr(L"AI Director の設定");
	if (aws) {
		if (region.empty() || workspace.empty()) {
			MessageBoxW(hwnd, tr(L"Claude Platform on AWS を使うには、AWSリージョンとワークスペースIDの入力が必要です。"), title, MB_OK | MB_ICONWARNING);
			return false;
		}
		if (to_utf8(region).find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos) {
			MessageBoxW(hwnd, tr(L"AWSリージョンは us-west-2 のような形式で入力してください。"), title, MB_OK | MB_ICONWARNING);
			return false;
		}
		if (workspace.rfind(L"wrkspc_", 0) != 0
			&& MessageBoxW(hwnd, tr(L"ワークスペースIDは通常 wrkspc_ で始まります。\nこのまま保存しますか？"), title, MB_YESNO | MB_ICONWARNING) != IDYES) {
			return false;
		}
		if (key.rfind("sk-ant-", 0) == 0
			&& MessageBoxW(hwnd, tr(L"入力されたキーは Claude Console のキーのようです。Claude Platform on AWS では AWSコンソールで発行したキーを使います。\nこのまま保存しますか？"), title, MB_YESNO | MB_ICONWARNING) != IDYES) {
			return false;
		}
	} else if (!key.empty() && key.rfind("sk-ant-api", 0) != 0) {
		if (MessageBoxW(hwnd, tr(L"入力された文字列は Claude Console のAPIキーの形式 (sk-ant-api… で始まる) ではありません。\nAWSコンソールで発行したキーの場合は、接続先を「Claude Platform on AWS」にしてください。\nこのまま保存しますか？"),
			title, MB_YESNO | MB_ICONWARNING) != IDYES) {
			return false;
		}
	}
	write_setting(L"provider", aws ? L"aws" : L"anthropic");
	// キー欄が空欄の場合は、保存済みのキーを変更しない
	if (!key.empty()) write_setting(aws ? L"aws_api_key" : L"api_key", protect(key));
	if (aws) {
		write_setting(L"aws_region", region);
		write_setting(L"aws_workspace_id", workspace);
	}
	std::wstring model = control_text(dialog.model), effort = control_text(dialog.effort);
	if (!model.empty()) write_setting(L"model", model);
	if (!effort.empty()) write_setting(L"effort", effort);
	return true;
}

LRESULT CALLBACK settings_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
	auto dialog = (SettingsDialog*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
	switch (message) {
		case WM_COMMAND:
			if (!dialog) break;
			if (LOWORD(wparam) == IDC_PROVIDER && HIWORD(wparam) == CBN_SELCHANGE) {
				update_provider_fields(*dialog);
				return 0;
			}
			if (LOWORD(wparam) == IDOK) {
				if (save_settings(hwnd, *dialog)) dialog->closed = true;
				return 0;
			}
			if (LOWORD(wparam) == IDCANCEL) {
				dialog->closed = true;
				return 0;
			}
			break;
		case WM_CLOSE:
			if (dialog) dialog->closed = true;
			return 0;
	}
	return DefWindowProcW(hwnd, message, wparam, lparam);
}

void show_settings(HWND owner) {
	static bool registered = false;
	if (!registered) {
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.lpszClassName = L"AIDirectorSettings";
		wc.lpfnWndProc = settings_proc;
		wc.hInstance = g_instance;
		wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
		wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
		RegisterClassExW(&wc);
		registered = true;
	}
	HWND root = GetAncestor(owner, GA_ROOT);
	UINT dpi = GetDpiForWindow(root ? root : owner);
	auto px = [dpi](int value) { return MulDiv(value, dpi, 96); };

	SettingsDialog dialog;
	RECT area{ 0, 0, px(540), px(346) };
	AdjustWindowRectEx(&area, WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME);
	RECT owner_rect{};
	GetWindowRect(root, &owner_rect);
	int width = area.right - area.left, height = area.bottom - area.top;
	dialog.window = CreateWindowExW(WS_EX_DLGMODALFRAME, L"AIDirectorSettings", tr(L"AI Director の設定"), WS_POPUP | WS_CAPTION | WS_SYSMENU,
		owner_rect.left + (owner_rect.right - owner_rect.left - width) / 2, owner_rect.top + (owner_rect.bottom - owner_rect.top - height) / 2,
		width, height, root, nullptr, g_instance, nullptr);
	if (!dialog.window) return;

	NONCLIENTMETRICSW metrics{ sizeof(metrics) };
	SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, dpi);
	HFONT font = CreateFontIndirectW(&metrics.lfMessageFont);
	auto add = [&](LPCWSTR cls, LPCWSTR text, DWORD style, int x, int y, int w, int h, int id) {
		HWND control = CreateWindowExW(wcscmp(cls, WC_EDITW) == 0 ? WS_EX_CLIENTEDGE : 0, cls, text, WS_CHILD | WS_VISIBLE | style,
			px(x), px(y), px(w), px(h), dialog.window, (HMENU)(INT_PTR)id, g_instance, nullptr);
		SendMessageW(control, WM_SETFONT, (WPARAM)font, TRUE);
		return control;
	};
	const int label = 16, field = 136, field_width = 388;
	add(WC_STATICW, tr(L"接続先"), 0, label, 19, 116, 20, 0);
	dialog.provider = add(WC_COMBOBOXW, L"", WS_TABSTOP | CBS_DROPDOWNLIST, field, 16, 260, 200, IDC_PROVIDER);
	SendMessageW(dialog.provider, CB_ADDSTRING, 0, (LPARAM)L"Claude API (Anthropic)");
	SendMessageW(dialog.provider, CB_ADDSTRING, 0, (LPARAM)L"Claude Platform on AWS");
	SendMessageW(dialog.provider, CB_SETCURSEL, read_setting(L"provider", L"anthropic") == L"aws" ? 1 : 0, 0);

	add(WC_STATICW, tr(L"APIキー"), 0, label, 53, 116, 20, 0);
	dialog.key = add(WC_EDITW, L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, field, 50, field_width, 24, IDC_KEY);
	dialog.key_help = add(WC_STATICW, L"", 0, field, 79, field_width, 38, IDC_KEY_HELP);

	add(WC_STATICW, tr(L"AWSリージョン"), 0, label, 127, 116, 20, 0);
	dialog.region = add(WC_EDITW, setting_or_env(L"aws_region", L"AWS_REGION").c_str(), WS_TABSTOP | ES_AUTOHSCROLL, field, 124, 160, 24, IDC_REGION);
	SendMessageW(dialog.region, EM_SETCUEBANNER, TRUE, (LPARAM)L"us-west-2");
	add(WC_STATICW, tr(L"ワークスペースID"), 0, label, 159, 116, 20, 0);
	dialog.workspace = add(WC_EDITW, setting_or_env(L"aws_workspace_id", L"ANTHROPIC_AWS_WORKSPACE_ID").c_str(), WS_TABSTOP | ES_AUTOHSCROLL, field, 156, 260, 24, IDC_WORKSPACE);
	SendMessageW(dialog.workspace, EM_SETCUEBANNER, TRUE, (LPARAM)L"wrkspc_...");

	add(WC_STATICW, tr(L"モデル"), 0, label, 199, 116, 20, 0);
	dialog.model = add(WC_COMBOBOXW, L"", WS_TABSTOP | CBS_DROPDOWN | WS_VSCROLL, field, 196, 260, 200, IDC_MODEL);
	for (LPCWSTR name : { L"claude-opus-5-5", L"claude-fable-5-2", L"claude-sonnet-5-5", L"claude-haiku-5-5" }) {
		SendMessageW(dialog.model, CB_ADDSTRING, 0, (LPARAM)name);
	}
	SetWindowTextW(dialog.model, read_setting(L"model", L"claude-opus-5-5").c_str());
	add(WC_STATICW, tr(L"考える深さ"), 0, label, 233, 116, 20, 0);
	dialog.effort = add(WC_COMBOBOXW, L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, field, 230, 260, 200, IDC_EFFORT);
	for (LPCWSTR name : { L"low", L"medium", L"high", L"xhigh", L"max" }) {
		SendMessageW(dialog.effort, CB_ADDSTRING, 0, (LPARAM)name);
	}
	if (SendMessageW(dialog.effort, CB_SELECTSTRING, (WPARAM)-1, (LPARAM)read_setting(L"effort", L"medium").c_str()) == CB_ERR) {
		SendMessageW(dialog.effort, CB_SELECTSTRING, (WPARAM)-1, (LPARAM)L"medium");
	}
	add(WC_STATICW, tr(L"深いほど丁寧ですが、時間と料金が増えます。キーはこのPCのWindowsユーザーに紐付けて暗号化して保存されます。"), 0, field, 260, field_width, 36, 0);
	add(WC_BUTTONW, L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, 336, 304, 90, 28, IDOK);
	add(WC_BUTTONW, tr(L"キャンセル"), WS_TABSTOP, 434, 304, 90, 28, IDCANCEL);
	update_provider_fields(dialog);
	// 子コントロールの準備が出来てから通知を受け取る
	SetWindowLongPtrW(dialog.window, GWLP_USERDATA, (LONG_PTR)&dialog);

	// モーダル表示
	EnableWindow(root, FALSE);
	ShowWindow(dialog.window, SW_SHOW);
	SetFocus(dialog.key);
	MSG msg;
	while (!dialog.closed && GetMessageW(&msg, nullptr, 0, 0) > 0) {
		if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE && (msg.hwnd == dialog.window || IsChild(dialog.window, msg.hwnd))) {
			dialog.closed = true;
			continue;
		}
		if (!IsDialogMessageW(dialog.window, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
	EnableWindow(root, TRUE);
	DestroyWindow(dialog.window);
	DeleteObject(font);
	SetForegroundWindow(root);
}

//----------------------------------------------------------------------------
// AIへの依頼の実行
//----------------------------------------------------------------------------
// ワーカースレッドから、メインスレッドで処理を実行して完了を待つ。中止された場合はfalse
bool run_on_main_thread(std::function<void()> work) {
	auto call = std::make_shared<MainThreadCall>();
	call->work = std::move(work);
	if (!PostMessageW(g_window, WM_APP_TOOL, 0, (LPARAM)new std::shared_ptr<MainThreadCall>(call))) return false;
	while (WaitForSingleObject(call->done, 100) == WAIT_TIMEOUT) {
		if (g_agent.cancelled()) return false;
	}
	return true;
}

// 描画完了の通知 (本体のイベント通知スレッドから呼ばれる)
void on_scene_rendered(void* param, int, const void* buffer, int width, int height, int pitch) {
	std::unique_ptr<std::shared_ptr<RenderResult>> holder((std::shared_ptr<RenderResult>*)param);
	RenderResult& result = **holder;
	result.jpeg = media::encode_jpeg_base64((const uint8_t*)buffer, width, height, pitch, media::PixelOrder::RGBA, result.max_side);
	SetEvent(result.done);
}

// ツール view_project_frames : 編集中のシーンを描画した画像をAIに見せる
json tool_view_project_frames(const json& input) {
	if (!input.contains("times") || !input["times"].is_array() || input["times"].empty()) {
		return { {"error", "times (見たい時間・秒の配列) を指定してください。"} };
	}
	if (input["times"].size() > 8) return { {"error", "times は1回に8個までです。"} };
	int max_side = input["times"].size() <= 2 ? 1024 : input["times"].size() <= 4 ? 768 : 512;
	json images = json::array(), failed = json::array();
	for (const auto& value : input["times"]) {
		if (!value.is_number()) continue;
		double seconds = value.get<double>();
		auto render = std::make_shared<RenderResult>();
		render->max_side = max_side;
		bool requested = false;
		// 描画の依頼はメインスレッドから行い、結果は通知スレッドで受け取る
		bool posted = run_on_main_thread([&] {
			auto param = new std::shared_ptr<RenderResult>(render);
			requested = host_tools::request_scene_render(seconds, param, on_scene_rendered);
			if (!requested) delete param;
		});
		if (!posted) return { {"error", "ユーザーが中止しました。"} };
		bool done = false;
		for (int waited = 0; requested && waited < 600 && !done; waited++) {
			done = WaitForSingleObject(render->done, 100) == WAIT_OBJECT_0;
			if (g_agent.cancelled()) return { {"error", "ユーザーが中止しました。"} };
		}
		if (!done || render->jpeg.empty()) {
			failed.push_back(seconds);
			continue;
		}
		char label[64];
		snprintf(label, sizeof(label), "編集中のシーン %.2f秒", seconds);
		images.push_back({ {"label", label}, {"media_type", "image/jpeg"}, {"data", render->jpeg} });
	}
	if (images.empty()) return { {"error", "シーンを描画出来ませんでした (ファイル出力中などは描画出来ません)。"} };
	json result = { {"frames", images.size()}, {"_images", images} };
	if (!failed.empty()) result["failed_times"] = failed;
	return result;
}

// カタログの検索 (本体のAPIは使わず、通信をすることがあるので、呼んだスレッドで直接行う)
json run_catalog_tool(const std::string& name, const json& input) {
	static std::once_flag once;
	std::call_once(once, [] { catalog::set_folders(g_config && g_config->app_data_path ? g_config->app_data_path : L""); });
	return catalog::run(name, input);
}

// AIが要求したツールを実行する (ワーカースレッドから呼ばれる)
json run_tool_from_worker(const std::string& name, const json& input) {
	static std::once_flag folder_once;
	std::call_once(folder_once, [] { host_tools::set_data_folder(g_config && g_config->app_data_path ? g_config->app_data_path : L""); });
	// 動画ファイルの解析は時間が掛かり、本体のAPIも使わないので、このスレッドで直接行う
	if (name == "view_reference_video") return media::tool_view_reference_video(input, g_cancel_flag);
	if (name == "view_media_files") return media::tool_view_media_files(input, g_cancel_flag);
	if (name == "view_project_frames") return tool_view_project_frames(input);
	if (catalog::is_catalog_tool(name)) return run_catalog_tool(name, input);
	if (name == "analyze_music") return audio::tool_analyze_music(input, g_cancel_flag);
	if (name == "read_lyrics") return audio::tool_read_lyrics(input);
	// 本体の編集APIはメインスレッドで呼ぶ必要があるので、ウィンドウへ依頼して完了を待つ
	json output;
	if (!run_on_main_thread([&] { output = host_tools::run(name, input); })) {
		return { {"error", "ユーザーが中止しました。"} };
	}
	return output;
}

// 依頼文の先頭に「参考動画: …」「素材フォルダ: …」の行を足す。依頼文がまだ無い場合は、よくある依頼の文面も入れる
void add_prompt_line(const std::wstring& line, const std::wstring& default_request) {
	int length = GetWindowTextLengthW(g_prompt);
	std::wstring text(length + 1, L'\0');
	GetWindowTextW(g_prompt, text.data(), length + 1);
	text.resize(length);
	// 既に参考動画と素材フォルダの片方が入っている場合は、両方を使う依頼文に置き換える
	const std::wstring reference_request = tr(L"この参考動画の構成・テロップ・演出を、今のプロジェクトに再現してください。");
	const std::wstring material_request = tr(L"このフォルダの写真・動画を材料にして、動画を作ってください。");
	const std::wstring both_request = tr(L"素材フォルダの写真・動画を材料にして、参考動画と同じ構成・テロップ・演出の動画を作ってください。");
	bool replaced = false;
	for (const std::wstring& old : { reference_request, material_request }) {
		size_t at = text.find(old);
		if (at != std::wstring::npos && old != default_request) {
			text.replace(at, old.size(), both_request);
			replaced = true;
		}
	}
	if (replaced || text.find_first_not_of(L" \t\r\n") != std::wstring::npos) {
		text = line + L"\r\n" + text;
	} else {
		text = line + L"\r\n" + default_request;
	}
	SetWindowTextW(g_prompt, text.c_str());
	SetFocus(g_prompt);
	SendMessageW(g_prompt, EM_SETSEL, text.size(), text.size());
}

// 参考動画のファイルを選んで、依頼文にパスを書き足す
void choose_reference_video(HWND owner) {
	wchar_t file[2048] = L"";
	OPENFILENAMEW dialog{};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = GetAncestor(owner, GA_ROOT);
	dialog.lpstrFilter = L"動画ファイル\0*.mp4;*.mov;*.m4v;*.wmv;*.avi;*.mkv;*.webm;*.ts;*.mts\0すべてのファイル\0*.*\0";
	dialog.lpstrFile = file;
	dialog.nMaxFile = 2048;
	dialog.lpstrTitle = tr(L"参考動画を選択");
	dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
	if (!GetOpenFileNameW(&dialog)) return;

	add_prompt_line(std::wstring(L"参考動画: ") + file, tr(L"この参考動画の構成・テロップ・演出を、今のプロジェクトに再現してください。"));
}

// BGM のファイルを選んで、依頼文にパスを書き足す
void choose_music(HWND owner) {
	wchar_t file[2048] = L"";
	OPENFILENAMEW dialog{};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = GetAncestor(owner, GA_ROOT);
	dialog.lpstrFilter = L"音声・動画ファイル\0*.mp3;*.wav;*.m4a;*.aac;*.wma;*.flac;*.mp4;*.mov;*.m4v;*.wmv;*.avi;*.mkv\0すべてのファイル\0*.*\0";
	dialog.lpstrFile = file;
	dialog.nMaxFile = 2048;
	dialog.lpstrTitle = tr(L"BGMを選択 (音声ファイル、または音声の入った動画)");
	dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
	if (!GetOpenFileNameW(&dialog)) return;

	bool has_objects = false;
	if (g_edit) {
		EDIT_INFO info{};
		g_edit->get_edit_info(&info, sizeof(info));
		has_objects = info.frame_max > 0;
	}
	add_prompt_line(std::wstring(L"BGM: ") + file, has_objects
		? tr(L"このBGMの曲調と歌詞を分析して、今のプロジェクトを、曲の流れに合う構成 (場面の切り替え・素材・演出) に直してください。")
		: tr(L"このBGMの曲調と歌詞を分析して、曲の流れに合う構成で動画を作ってください。"));
}

// 素材フォルダを選んで、依頼文にパスを書き足す
void choose_material_folder(HWND owner) {
	HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	std::wstring folder;
	{
		Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
		if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
			DWORD options = 0;
			dialog->GetOptions(&options);
			dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
			dialog->SetTitle(tr(L"素材フォルダを選択 (写真・動画が入ったフォルダ)"));
			Microsoft::WRL::ComPtr<IShellItem> item;
			if (SUCCEEDED(dialog->Show(GetAncestor(owner, GA_ROOT))) && SUCCEEDED(dialog->GetResult(&item))) {
				PWSTR path = nullptr;
				if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
					folder = path;
					CoTaskMemFree(path);
				}
			}
		}
	}
	if (SUCCEEDED(init)) CoUninitialize();
	if (folder.empty()) return;
	// 既にタイムラインにオブジェクトがある時は、作り直しではなく「今のプロジェクトに埋め込む」依頼文にする
	json timeline = host_tools::run("get_timeline", json::object());
	bool has_objects = timeline.contains("objects") && timeline["objects"].is_array() && !timeline["objects"].empty();
	add_prompt_line(L"素材フォルダ: " + folder, has_objects
		? tr(L"今のプロジェクトの構成・テロップはそのままにして、素材を入れる場所 (仮の枠) に、このフォルダの写真・動画を埋め込んでください。")
		: tr(L"このフォルダの写真・動画を材料にして、動画を作ってください。"));
}

void start_request(const std::wstring& request) {
	if (g_running) return;
	if (g_worker.joinable()) g_worker.join();

	auto config = std::make_shared<LlmConfig>();
	std::wstring problem = load_llm_config(*config);
	if (!problem.empty()) {
		append_log(problem);
		return;
	}

	// 会話の最初だけ、使えるエフェクトや導入済みプラグインの一覧を添える
	std::string content;
	if (g_messages.empty()) {
		content += "<environment>\n" + host_tools::describe_environment() + "\n</environment>\n\n";
	}
	content += "<current_state>\n" + host_tools::describe_current_state() + "\n</current_state>\n\n";
	content += to_utf8(request);
	g_messages.push_back({ {"role", "user"}, {"content", content} });

	append_log(L"");
	append_log(L"● " + request);
	set_running(true);
	g_agent.reset_cancel();
	g_cancel_flag = false;
	g_agent.log = post_log;
	g_agent.run_tool = run_tool_from_worker;
	g_worker = std::thread([config] {
		std::string error;
		bool ok = g_agent.run(*config, kSystemPrompt, host_tools::tool_definitions(), g_messages, error);
		if (!ok) post_log("✕ " + error);
		PostMessageW(g_window, WM_APP_DONE, ok, 0);
	});
}

void on_run() {
	int length = GetWindowTextLengthW(g_prompt);
	if (length <= 0) return;
	std::wstring request(length + 1, L'\0');
	GetWindowTextW(g_prompt, request.data(), length + 1);
	request.resize(length);
	if (request.find_first_not_of(L" \t\r\n　") == std::wstring::npos) return;
	SetWindowTextW(g_prompt, L"");
	start_request(request);
}

//----------------------------------------------------------------------------
// 自己テスト (開発用)
// 環境変数 AIDIRECTOR_SELFTEST にJSONファイルのパスを指定して起動すると、
// 記述されたツールを順に実行して結果を <パス>.out.json に書き出す。
//----------------------------------------------------------------------------
void run_selftest() {
	std::ifstream file(to_wide(g_selftest_path));
	json spec = json::parse(file, nullptr, false);
	json output = json::object();
	if (spec.is_object()) {
		if (spec.value("create_project", false)) {
			EDIT_INFO::COLOR black{ 0, 0, 0, 255 };
			output["create_project"] = g_edit->create_project(1920, 1080, 30, 1, 48000, black, false);
		}
		if (spec.value("environment", false)) {
			output["environment"] = json::parse(host_tools::describe_environment(), nullptr, false);
			output["current_state"] = json::parse(host_tools::describe_current_state(), nullptr, false);
		}
		json results = json::array();
		host_tools::set_data_folder(g_config && g_config->app_data_path ? g_config->app_data_path : L"");
		if (spec.contains("tools") && spec["tools"].is_array()) {
			for (const auto& call : spec["tools"]) {
				std::string name = call.value("name", "");
				json input = call.contains("input") ? call["input"] : json::object();
				results.push_back({ {"name", name}, {"input", input}, {"output", catalog::is_catalog_tool(name) ? run_catalog_tool(name, input) : name == "analyze_music" ? audio::tool_analyze_music(input, g_cancel_flag) : name == "read_lyrics" ? audio::tool_read_lyrics(input) : host_tools::run(name, input)} });
			}
		}
		output["tools"] = results;
	} else {
		output["error"] = "selftest spec is not a JSON object";
	}
	std::ofstream out(to_wide(g_selftest_path + ".out.json"), std::ios::binary);
	out << output.dump(1, '\t', false, json::error_handler_t::replace);
	out.close();
	if (spec.is_object() && spec.contains("prompt") && spec["prompt"].is_string()) {
		start_request(to_wide(spec["prompt"].get<std::string>()));
	} else if (spec.is_object() && spec.contains("render_times")) {
		// シーンの描画は別スレッドから依頼して待つ必要がある (AIのツール実行と同じ経路)
		if (g_worker.joinable()) g_worker.join();
		g_agent.reset_cancel();
		g_worker = std::thread([times = spec["render_times"], path = g_selftest_path] {
			json result = tool_view_project_frames({ {"times", times} });
			if (result.contains("_images")) {
				int index = 0;
				for (auto& image : result["_images"]) {
					std::string data = image.value("data", "");
					DWORD size = 0;
					CryptStringToBinaryA(data.c_str(), (DWORD)data.size(), CRYPT_STRING_BASE64, nullptr, &size, nullptr, nullptr);
					std::string bytes(size, '\0');
					CryptStringToBinaryA(data.c_str(), (DWORD)data.size(), CRYPT_STRING_BASE64, (BYTE*)bytes.data(), &size, nullptr, nullptr);
					std::ofstream jpeg(to_wide(path + ".frame" + std::to_string(index++) + ".jpg"), std::ios::binary);
					jpeg.write(bytes.data(), size);
					image["data"] = std::to_string(data.size()) + " chars";
				}
			}
			std::ofstream render(to_wide(path + ".render.json"), std::ios::binary);
			render << result.dump(1, '\t', false, json::error_handler_t::replace);
		});
	}
}

void finish_selftest() {
	if (g_selftest_path.empty()) return;
	int length = GetWindowTextLengthW(g_log);
	std::wstring text(length + 1, L'\0');
	GetWindowTextW(g_log, text.data(), length + 1);
	text.resize(length);
	std::ofstream out(to_wide(g_selftest_path + ".log.txt"), std::ios::binary);
	out << to_utf8(text);
}

//----------------------------------------------------------------------------
// ウィンドウ
//----------------------------------------------------------------------------
LRESULT CALLBACK prompt_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
	// Ctrl+Enterで実行
	if (message == WM_KEYDOWN && wparam == VK_RETURN && GetKeyState(VK_CONTROL) < 0) {
		on_run();
		return 0;
	}
	if (message == WM_CHAR && wparam == L'\n' && GetKeyState(VK_CONTROL) < 0) return 0;
	if (message == WM_KEYDOWN && wparam == 'A' && GetKeyState(VK_CONTROL) < 0) {
		SendMessageW(hwnd, EM_SETSEL, 0, -1);
		return 0;
	}
	return CallWindowProcW(g_prompt_proc, hwnd, message, wparam, lparam);
}

void layout(HWND hwnd) {
	RECT rect;
	GetClientRect(hwnd, &rect);
	UINT dpi = GetDpiForWindow(hwnd);
	auto px = [dpi](int value) { return MulDiv(value, dpi, 96); };
	const int margin = px(6), button_height = px(26);
	// ボタンの幅は文字数に合わせて配分する
	const struct { HWND button; int weight; } buttons[] = {
		{ g_run, 20 }, { g_stop, 20 }, { g_reference, 32 }, { g_materials, 44 }, { g_music, 22 }, { g_new, 36 }, { g_settings, 20 },
	};
	auto place_buttons = [&](int x, int y, int width) {
		int total = 0;
		for (const auto& item : buttons) total += item.weight;
		int available = max(0, width - 6 * margin);
		for (const auto& item : buttons) {
			int button_width = min(px(item.weight * 5 / 2), available * item.weight / total);
			MoveWindow(item.button, x, y, button_width, button_height, TRUE);
			x += button_width + margin;
		}
	};
	int width = max(0, (int)rect.right - 2 * margin), height = max(0, (int)rect.bottom - 2 * margin);

	if (height < px(210) && width >= px(520)) {
		// 横長で低い場合 (タイムラインの上下などに配置された時) は、左に入力欄とボタン、右にログ
		int left = width * 45 / 100;
		int prompt_height = max(px(20), height - button_height - margin);
		MoveWindow(g_prompt, margin, margin, left, prompt_height, TRUE);
		place_buttons(margin, margin + prompt_height + margin, left);
		MoveWindow(g_log, margin + left + margin, margin, max(0, width - left - margin), height, TRUE);
		return;
	}
	// 通常は上から 入力欄・ボタン・ログ
	int prompt_height = max(px(40), min(px(120), (height - button_height - 2 * margin) * 2 / 5));
	int y = margin;
	MoveWindow(g_prompt, margin, y, width, prompt_height, TRUE);
	y += prompt_height + margin;
	place_buttons(margin, y, width);
	y += button_height + margin;
	MoveWindow(g_log, margin, y, width, max(0, (int)rect.bottom - y - margin), TRUE);
}

// ボタンを本体の配色で描画する
void draw_button(const DRAWITEMSTRUCT* item) {
	bool disabled = (item->itemState & ODS_DISABLED) != 0;
	bool pressed = (item->itemState & ODS_SELECTED) != 0;
	HBRUSH body = CreateSolidBrush(disabled ? g_button_disable : pressed ? g_button_press : g_button);
	FillRect(item->hDC, &item->rcItem, body);
	DeleteObject(body);
	if (item->itemState & ODS_FOCUS) {
		HBRUSH border = CreateSolidBrush(g_border);
		FrameRect(item->hDC, &item->rcItem, border);
		DeleteObject(border);
	}
	wchar_t text[64];
	GetWindowTextW(item->hwndItem, text, 64);
	SetBkMode(item->hDC, TRANSPARENT);
	SetTextColor(item->hDC, disabled ? g_text_disable : g_text);
	HGDIOBJ old = SelectObject(item->hDC, g_font);
	RECT rect = item->rcItem;
	DrawTextW(item->hDC, text, -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
	SelectObject(item->hDC, old);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
	switch (message) {
		case WM_SIZE:
			layout(hwnd);
			return 0;
		case WM_ERASEBKGND: {
			RECT rect;
			GetClientRect(hwnd, &rect);
			FillRect((HDC)wparam, &rect, g_background_brush);
			return 1;
		}
		case WM_CTLCOLOREDIT:
		case WM_CTLCOLORSTATIC:
			// ログ欄(読み取り専用)はSTATIC扱いで通知される
			SetTextColor((HDC)wparam, g_text);
			SetBkColor((HDC)wparam, g_edit_background);
			return (LRESULT)g_edit_brush;
		case WM_DRAWITEM:
			draw_button((const DRAWITEMSTRUCT*)lparam);
			return TRUE;
		case WM_COMMAND:
			switch (LOWORD(wparam)) {
				case IDC_RUN:
					on_run();
					SetFocus(g_prompt);
					return 0;
				case IDC_STOP:
					if (g_running) {
						append_log(tr(L"中止しています…"));
						g_cancel_flag = true;
						g_agent.cancel();
					}
					return 0;
				case IDC_NEW:
					if (!g_running) {
						g_messages = json::array();
						SetWindowTextW(g_log, L"");
						append_log(tr(L"新しい会話を始めます。"));
					}
					return 0;
				case IDC_SETTINGS:
					if (!g_running) show_settings(hwnd);
					return 0;
				case IDC_MATERIALS:
					if (!g_running) choose_material_folder(hwnd);
					return 0;
				case IDC_MUSIC:
					if (!g_running) choose_music(hwnd);
					return 0;
				case IDC_REFERENCE:
					if (!g_running) choose_reference_video(hwnd);
					return 0;
			}
			break;
		case WM_APP_LOG: {
			std::unique_ptr<std::wstring> text((std::wstring*)lparam);
			append_log(*text);
			return 0;
		}
		case WM_APP_TOOL: {
			std::unique_ptr<std::shared_ptr<MainThreadCall>> holder((std::shared_ptr<MainThreadCall>*)lparam);
			MainThreadCall& call = **holder;
			// 依頼元が中止で待つのをやめている場合は、参照先が無くなっているので実行しない
			if (!g_agent.cancelled()) {
				call.work();
				SetEvent(call.done);
			}
			return 0;
		}
		case WM_APP_DONE:
			if (g_worker.joinable()) g_worker.join();
			set_running(false);
			if (wparam) append_log(tr(L"✓ 完了しました。"));
			finish_selftest();
			return 0;
		case WM_TIMER:
			if (wparam == TIMER_SELFTEST) {
				KillTimer(hwnd, TIMER_SELFTEST);
				run_selftest();
				return 0;
			}
			break;
	}
	return DefWindowProcW(hwnd, message, wparam, lparam);
}

COLORREF color_from_code(int code) {
	return RGB((code >> 16) & 0xff, (code >> 8) & 0xff, code & 0xff);
}

bool create_window() {
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpszClassName = L"AIDirectorWindow";
	wc.lpfnWndProc = window_proc;
	wc.hInstance = g_instance;
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	if (!RegisterClassExW(&wc)) return false;

	// 本体の配色・フォントに合わせる
	if (g_config) {
		g_background = color_from_code(g_config->get_color_code(g_config, "Background"));
		g_text = color_from_code(g_config->get_color_code(g_config, "Text"));
		g_text_disable = color_from_code(g_config->get_color_code(g_config, "TextDisable"));
		g_border = color_from_code(g_config->get_color_code(g_config, "Border"));
		g_button = color_from_code(g_config->get_color_code(g_config, "ButtonBody"));
		g_button_press = color_from_code(g_config->get_color_code(g_config, "ButtonBodyPress"));
		g_button_disable = color_from_code(g_config->get_color_code(g_config, "ButtonBodyDisable"));
		auto lighten = [](int value) { return value < 128 ? min(255, value + 20) : max(0, value - 20); };
		g_edit_background = RGB(lighten(GetRValue(g_background)), lighten(GetGValue(g_background)), lighten(GetBValue(g_background)));
	}
	g_background_brush = CreateSolidBrush(g_background);
	g_edit_brush = CreateSolidBrush(g_edit_background);

	// 親ウィンドウの指定無しでWS_CHILDが作れないので一旦WS_POPUPで作成する (本体がWS_CHILDに変更する)
	g_window = CreateWindowExW(0, wc.lpszClassName, PLUGIN_NAME, WS_POPUP | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 480, 360, nullptr, nullptr, g_instance, nullptr);
	if (!g_window) return false;

	UINT dpi = GetDpiForWindow(g_window);
	LOGFONTW logfont{};
	FONT_INFO* info = g_config ? g_config->get_font_info(g_config, "Control") : nullptr;
	logfont.lfHeight = -MulDiv(info && info->size > 0 ? (int)info->size : 13, dpi, 96);
	logfont.lfCharSet = DEFAULT_CHARSET;
	wcscpy_s(logfont.lfFaceName, info && info->name && info->name[0] ? info->name : L"Yu Gothic UI");
	g_font = CreateFontIndirectW(&logfont);

	auto add = [](LPCWSTR cls, LPCWSTR text, DWORD style, int id) {
		HWND control = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, g_window, (HMENU)(INT_PTR)id, g_instance, nullptr);
		SendMessageW(control, WM_SETFONT, (WPARAM)g_font, TRUE);
		return control;
	};
	g_prompt = add(WC_EDITW, L"", WS_BORDER | WS_VSCROLL | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN, IDC_PROMPT);
	SendMessageW(g_prompt, EM_SETLIMITTEXT, 20000, 0);
	g_prompt_proc = (WNDPROC)SetWindowLongPtrW(g_prompt, GWLP_WNDPROC, (LONG_PTR)prompt_proc);
	g_run = add(WC_BUTTONW, tr(L"実行"), WS_TABSTOP | BS_OWNERDRAW, IDC_RUN);
	g_stop = add(WC_BUTTONW, tr(L"中止"), WS_TABSTOP | BS_OWNERDRAW | WS_DISABLED, IDC_STOP);
	g_reference = add(WC_BUTTONW, tr(L"参考動画"), WS_TABSTOP | BS_OWNERDRAW, IDC_REFERENCE);
	g_materials = add(WC_BUTTONW, tr(L"素材フォルダ"), WS_TABSTOP | BS_OWNERDRAW, IDC_MATERIALS);
	g_music = add(WC_BUTTONW, L"BGM", WS_TABSTOP | BS_OWNERDRAW, IDC_MUSIC);
	g_new = add(WC_BUTTONW, tr(L"新しい会話"), WS_TABSTOP | BS_OWNERDRAW, IDC_NEW);
	g_settings = add(WC_BUTTONW, tr(L"設定"), WS_TABSTOP | BS_OWNERDRAW, IDC_SETTINGS);
	g_log = add(WC_EDITW, L"", WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY, IDC_LOG);
	SendMessageW(g_log, EM_SETLIMITTEXT, 0, 0);
	append_log(tr(L"作りたい動画や直したい箇所を上の欄に文章で入力して「実行」(Ctrl+Enter) を押してください。"));
	append_log(tr(L"例: 「カーソル位置に白い文字で『ご視聴ありがとうございました』を3秒、フェードイン・アウト付きで入れて」"));
	if (read_setting(L"provider", L"anthropic") != L"aws" && read_setting(L"api_key", L"").empty() && environment_variable(L"ANTHROPIC_API_KEY").empty()) {
		append_log(tr(L"※ 最初に「設定」からAPIキーを入力してください。"));
	}
	layout(g_window);
	return true;
}

} // namespace

//----------------------------------------------------------------------------
// エクスポート関数
//----------------------------------------------------------------------------
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
	if (reason == DLL_PROCESS_ATTACH) g_instance = instance;
	return TRUE;
}

// 必要とする本体バージョン (2.1.23 : エフェクト一覧・図形一覧などの取得APIを利用する)
EXPORT DWORD RequiredVersion() {
	return 2012300;
}

EXPORT void InitializeLogger(LOG_HANDLE* logger) {
	g_logger = logger;
}

EXPORT void InitializeConfig(CONFIG_HANDLE* config) {
	g_config = config;
}

EXPORT COMMON_PLUGIN_TABLE* GetCommonPluginTable() {
	static COMMON_PLUGIN_TABLE table = {
		PLUGIN_NAME,
		L"AI Director version 1.0.0 : 自然文で動画編集を指示出来るAIアシスタント",
	};
	return &table;
}

EXPORT void RegisterPlugin(HOST_APP_TABLE* host) {
	if (!create_window()) {
		if (g_logger) g_logger->error(g_logger, L"ウィンドウを作成出来ませんでした");
		return;
	}
	host->register_config_menu(tr(L"AI Director の設定"), [](HWND hwnd, HINSTANCE) {
		if (!g_running) show_settings(hwnd);
	});
	host->register_window_client(PLUGIN_NAME, g_window);
	g_edit = host->create_edit_handle();
	host_tools::set_edit_handle(g_edit);

	g_selftest_path = environment_variable(L"AIDIRECTOR_SELFTEST");
	if (!g_selftest_path.empty()) SetTimer(g_window, TIMER_SELFTEST, 3000, nullptr);
}

EXPORT void UninitializePlugin() {
	// 実行中の依頼を止めてからDLLを解放させる
	g_cancel_flag = true;
	g_agent.cancel();
	if (g_worker.joinable()) g_worker.join();
	if (g_font) DeleteObject(g_font);
	if (g_background_brush) DeleteObject(g_background_brush);
	if (g_edit_brush) DeleteObject(g_edit_brush);
}
