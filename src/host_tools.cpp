// AIから呼び出される「ツール」の実装 (AviUtl2本体の編集APIを操作する)
//
// AIとのやり取りでは人間のUI表示に合わせて
//   ・レイヤー番号は1始まり
//   ・時間は秒 (小数可)
// を使い、ここで本体APIの0始まりのレイヤー番号・フレーム番号へ変換する。
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <map>
#include <sstream>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include <aviutl2_sdk/plugin2.h>

#include "host_tools.h"
#include "media.h"
#include "tools_schema.h"
#include "util.h"

namespace host_tools {

namespace {

EDIT_HANDLE* g_edit = nullptr;

json error(const std::string& message) {
	return json{ {"error", message} };
}

//----------------------------------------------------------------------------
// 時間・レイヤーの変換
//----------------------------------------------------------------------------
struct Scene {
	EDIT_INFO info{};
	double fps = 30.0;

	int to_frame(double sec) const {
		return (int)std::llround(sec * fps);
	}
	double to_sec(int frame) const {
		return std::round(frame / fps * 1000.0) / 1000.0;
	}
};

Scene get_scene() {
	Scene scene;
	g_edit->get_edit_info(&scene.info, sizeof(scene.info));
	if (scene.info.rate > 0 && scene.info.scale > 0) {
		scene.fps = (double)scene.info.rate / scene.info.scale;
	}
	return scene;
}

// 設定値をエイリアスファイルと同じ文字列形式にする
std::string value_to_string(const json& value) {
	if (value.is_string()) return value.get<std::string>();
	if (value.is_boolean()) return value.get<bool>() ? "1" : "0";
	if (value.is_number_integer()) return std::to_string(value.get<int64_t>());
	if (value.is_number()) {
		char buffer[64];
		snprintf(buffer, sizeof(buffer), "%.2f", value.get<double>());
		return buffer;
	}
	return value.dump();
}

// 色の項目に "#ff0000" のように # を付けると本体が別の色として解釈してしまうので取り除く
std::string normalize_value(const std::string& item, std::string value) {
	if (item.find("色") != std::string::npos && value.size() == 7 && value[0] == '#'
		&& value.find_first_not_of("0123456789abcdefABCDEF", 1) == std::string::npos) {
		value.erase(0, 1);
	}
	return value;
}

const char* effect_type_name(int type) {
	switch (type) {
		case EDIT_HANDLE::EFFECT_TYPE_FILTER: return "filter";
		case EDIT_HANDLE::EFFECT_TYPE_INPUT: return "input";
		case EDIT_HANDLE::EFFECT_TYPE_TRANSITION: return "transition";
		case EDIT_HANDLE::EFFECT_TYPE_CONTROL: return "control";
		case EDIT_HANDLE::EFFECT_TYPE_OUTPUT: return "output";
	}
	return "other";
}

const char* item_type_name(int type) {
	static const char* names[] = {
		"?", "integer", "number(trackbar)", "check", "text", "string", "file", "color", "select", "scene",
		"layer_range", "combo", "mask", "font", "figure", "data", "folder", "number_group", "group", "separator", "color_list",
	};
	if (type >= 1 && type < (int)(sizeof(names) / sizeof(names[0]))) return names[type];
	return "?";
}

const char* module_type_name(int type) {
	switch (type) {
		case MODULE_INFO::TYPE_SCRIPT_FILTER: return "filter_script";
		case MODULE_INFO::TYPE_SCRIPT_OBJECT: return "object_script";
		case MODULE_INFO::TYPE_SCRIPT_CAMERA: return "camera_script";
		case MODULE_INFO::TYPE_SCRIPT_TRACK: return "track_script";
		case MODULE_INFO::TYPE_SCRIPT_MODULE: return "script_module";
		case MODULE_INFO::TYPE_PLUGIN_INPUT: return "input_plugin";
		case MODULE_INFO::TYPE_PLUGIN_OUTPUT: return "output_plugin";
		case MODULE_INFO::TYPE_PLUGIN_FILTER: return "filter_plugin";
		case MODULE_INFO::TYPE_PLUGIN_COMMON: return "common_plugin";
	}
	return "other";
}

//----------------------------------------------------------------------------
// 参照セクション・編集セクションをラムダで使う為の補助
//----------------------------------------------------------------------------
template <typename F>
bool read_section(F&& func) {
	return g_edit->call_read_section_param(&func, [](void* param, EDIT_SECTION* edit) {
		(*static_cast<F*>(param))(edit);
	});
}

template <typename F>
bool edit_section(F&& func) {
	return g_edit->call_edit_section_param(&func, [](void* param, EDIT_SECTION* edit) {
		(*static_cast<F*>(param))(edit);
	});
}

const char* kCannotRead = "現在プロジェクトを参照出来ません (ファイル出力中など)。";
const char* kCannotEdit = "現在プロジェクトを編集出来ません (ファイル出力中・プレビュー再生中・ドラッグ操作中など)。";

// レイヤー上のオブジェクトを先頭から順に列挙する。funcがfalseを返したら中断
template <typename F>
void for_each_object(EDIT_SECTION* edit, int layer, F&& func) {
	int frame = 0;
	for (int guard = 0; guard < 100000; guard++) {
		OBJECT_HANDLE object = edit->find_object(layer, frame);
		if (!object) break;
		OBJECT_LAYER_FRAME position = edit->get_object_layer_frame(object);
		if (!func(object, position)) break;
		frame = max(position.end, frame) + 1;
	}
}

// 指定のフレームに掛かっているオブジェクトを探す
OBJECT_HANDLE object_at(EDIT_SECTION* edit, int layer, int frame) {
	OBJECT_HANDLE found = nullptr;
	for_each_object(edit, layer, [&](OBJECT_HANDLE object, const OBJECT_LAYER_FRAME& position) {
		if (position.start > frame) return false;
		if (position.end >= frame) {
			found = object;
			return false;
		}
		return true;
	});
	return found;
}

// 指定範囲に重なるオブジェクトがあるか
bool is_occupied(EDIT_SECTION* edit, int layer, int start, int end) {
	bool occupied = false;
	for_each_object(edit, layer, [&](OBJECT_HANDLE, const OBJECT_LAYER_FRAME& position) {
		if (position.start > end) return false;
		if (position.end >= start) {
			occupied = true;
			return false;
		}
		return true;
	});
	return occupied;
}

std::vector<std::string> effect_names(EDIT_SECTION* edit, OBJECT_HANDLE object) {
	std::vector<std::string> names;
	int count = edit->get_effect_list(object, nullptr, 0);
	if (count <= 0) return names;
	std::vector<EFFECT_HANDLE> effects(count);
	count = edit->get_effect_list(object, effects.data(), count);
	for (int i = 0; i < count; i++) {
		names.push_back(to_utf8(edit->get_effect_name(effects[i])));
	}
	return names;
}

json describe_object(EDIT_SECTION* edit, const Scene& scene, OBJECT_HANDLE object) {
	OBJECT_LAYER_FRAME position = edit->get_object_layer_frame(object);
	json result = {
		{"layer", position.layer + 1},
		{"start", scene.to_sec(position.start)},
		{"end", scene.to_sec(position.end + 1)},
		{"effects", effect_names(edit, object)},
	};
	if (LPCWSTR name = edit->get_object_name(object)) {
		result["name"] = to_utf8(name);
	}
	return result;
}

//----------------------------------------------------------------------------
// 参照系ツール
//----------------------------------------------------------------------------
json project_info_json(const Scene& scene) {
	const EDIT_INFO& info = scene.info;
	return {
		{"width", info.width},
		{"height", info.height},
		{"fps", std::round(scene.fps * 1000.0) / 1000.0},
		{"frame_rate", {{"rate", info.rate}, {"scale", info.scale}}},
		{"sample_rate", info.sample_rate},
		{"cursor_time", scene.to_sec(info.frame)},
		{"cursor_layer", info.layer + 1},
		{"total_duration", scene.to_sec(info.frame_max + (info.frame_max > 0 ? 1 : 0))},
		{"max_used_layer", info.layer_max + 1},
		{"selected_range",
			info.select_range_start < 0
				? json(nullptr)
				: json{{"start", scene.to_sec(info.select_range_start)}, {"end", scene.to_sec(info.select_range_end + 1)}}},
	};
}

json tool_get_project_info(const json&) {
	Scene scene = get_scene();
	json result = project_info_json(scene);
	// BPMのグリッド (ユーザーや以前の解析が設定したテンポ) とマーク
	if (scene.info.grid_bpm_tempo > 0) {
		result["grid_bpm"] = { {"bpm", std::round(scene.info.grid_bpm_tempo * 100.0) / 100.0}, {"beat", scene.info.grid_bpm_beat},
			{"offset", std::round(scene.info.grid_bpm_offset * 1000.0) / 1000.0} };
	}
	json marks = json::array();
	read_section([&](EDIT_SECTION* edit) {
		if (!edit->get_mark_frame_list) return;
		int count = edit->get_mark_frame_list(nullptr, 0);
		if (count <= 0) return;
		std::vector<int> frames(count);
		count = edit->get_mark_frame_list(frames.data(), count);
		for (int i = 0; i < count && i < 200; i++) {
			json mark = { {"time", scene.to_sec(frames[i])} };
			LPCWSTR memo = edit->get_mark_frame_memo ? edit->get_mark_frame_memo(frames[i]) : nullptr;
			if (memo && memo[0]) mark["memo"] = to_utf8(memo);
			marks.push_back(std::move(mark));
		}
	});
	if (!marks.empty()) result["marks"] = marks;
	return result;
}

//----------------------------------------------------------------------------
// スクリプト (.anm2 など) の先頭に書かれた設定項目の定義を読む
// 本体のAPIでは項目名と種類しか分からないので、値の範囲・初期値・選択肢はここから補う
//----------------------------------------------------------------------------
struct ScriptItem {
	std::string kind;
	bool has_range = false;
	double minimum = 0, maximum = 0;
	std::string default_value;
	std::vector<std::string> choices;
};
std::wstring g_data_folder;
bool g_script_loaded = false;
std::map<std::string, std::map<std::string, ScriptItem>> g_script_items;	// エフェクト名 → 項目名 → 定義
std::map<std::string, std::string> g_script_information;					// エフェクト名 → 作者の説明

std::string trim_text(const std::string& text) {
	size_t a = text.find_first_not_of(" \t\r\n"), b = text.find_last_not_of(" \t\r\n");
	return a == std::string::npos ? std::string() : text.substr(a, b - a + 1);
}

std::vector<std::string> split_text(const std::string& text, char separator) {
	std::vector<std::string> parts;
	size_t at = 0;
	while (true) {
		size_t next = text.find(separator, at);
		parts.push_back(trim_text(text.substr(at, next == std::string::npos ? std::string::npos : next - at)));
		if (next == std::string::npos) break;
		at = next + 1;
	}
	return parts;
}

void parse_script_file(const std::wstring& path) {
	std::ifstream file(path, std::ios::binary);
	if (!file) return;
	std::ostringstream buffer;
	buffer << file.rdbuf();
	std::string text = buffer.str();
	if (text.size() > 4 * 1024 * 1024) return;
	if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
	// ファイル名 (先頭の @ と拡張子を除く)
	std::wstring name = path.substr(path.find_last_of(L"\\/") + 1);
	name = name.substr(0, name.find_last_of(L'.'));
	bool bundled = name == L"script";	// 本体付属のスクリプトは、区切りの名前がそのままエフェクト名になる
	if (!name.empty() && name[0] == L'@') name.erase(0, 1);
	std::string base = to_utf8(name);

	std::vector<std::string> keys = { base };
	std::istringstream reader(text);
	for (std::string row; std::getline(reader, row);) {
		row = trim_text(row);
		if (row.size() > 1 && row[0] == '@') {
			std::string section = trim_text(row.substr(1));
			keys = bundled ? std::vector<std::string>{ section } : std::vector<std::string>{ section + "@" + base, section };
			continue;
		}
		if (row.rfind("--", 0) != 0) continue;
		size_t colon = row.find(':');
		if (colon == std::string::npos) continue;
		std::string head = row.substr(2, colon - 2), body = row.substr(colon + 1);
		std::string kind = head.substr(0, head.find_first_of("@0123456789"));
		if (kind == "information") {
			for (const auto& key : keys) g_script_information.emplace(key, sanitize_utf8(trim_text(body).c_str()));
			continue;
		}
		if (kind != "track" && kind != "check" && kind != "color" && kind != "select" && kind != "file" && kind != "text" && kind != "string"
			&& kind != "font" && kind != "figure" && kind != "folder") continue;
		std::vector<std::string> parts = split_text(body, ',');
		if (parts.empty() || parts[0].empty()) continue;
		ScriptItem item;
		item.kind = kind;
		std::string item_name = parts[0];
		if (kind == "track" && parts.size() >= 4) {
			item.has_range = true;
			item.minimum = atof(parts[1].c_str());
			item.maximum = atof(parts[2].c_str());
			item.default_value = parts[3];
		} else if (kind == "select") {
			// 「項目名=初期値,選択肢=値,...」(項目名に = が無い書き方もある)
			std::string wanted;
			size_t equal = item_name.rfind('=');
			if (equal != std::string::npos) {
				wanted = trim_text(item_name.substr(equal + 1));
				item_name = trim_text(item_name.substr(0, equal));
			}
			for (size_t i = 1; i < parts.size(); i++) {
				size_t at = parts[i].rfind('=');
				std::string choice = trim_text(parts[i].substr(0, at));
				if (choice.empty()) continue;
				item.choices.push_back(sanitize_utf8(choice.c_str()));
				if (at != std::string::npos && !wanted.empty() && trim_text(parts[i].substr(at + 1)) == wanted) item.default_value = item.choices.back();
			}
			if (item.default_value.empty() && !item.choices.empty()) item.default_value = item.choices[0];
		} else if (parts.size() >= 2) {
			item.default_value = parts[1];
		}
		item.default_value = sanitize_utf8(item.default_value.c_str());
		item_name = sanitize_utf8(item_name.c_str());
		for (const auto& key : keys) g_script_items[key].emplace(item_name, item);
	}
}

void load_script_definitions() {
	if (g_script_loaded) return;
	g_script_loaded = true;
	static const wchar_t* kExtensions[] = { L".anm2", L".obj2", L".scn2", L".cam2", L".tra2" };
	auto is_script = [](const std::wstring& name) {
		size_t dot = name.find_last_of(L'.');
		if (dot == std::wstring::npos) return false;
		std::wstring extension = name.substr(dot);
		for (wchar_t& c : extension) c = (wchar_t)towlower(c);
		for (const wchar_t* wanted : kExtensions) if (extension == wanted) return true;
		return false;
	};
	// 導入されたスクリプトを先に読む (「効果名@ファイル名」で引けるもの)。本体付属は最後
	std::vector<std::wstring> folders;
	if (!g_data_folder.empty()) {
		std::wstring root = g_data_folder + L"Script\\";
		folders.push_back(root);
		WIN32_FIND_DATAW found{};
		HANDLE handle = FindFirstFileW((root + L"*").c_str(), &found);
		if (handle != INVALID_HANDLE_VALUE) {
			do {
				if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && found.cFileName[0] != L'.') folders.push_back(root + found.cFileName + L"\\");
			} while (FindNextFileW(handle, &found));
			FindClose(handle);
		}
	}
	wchar_t module[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, module, MAX_PATH);
	std::wstring app = module;
	app = app.substr(0, app.find_last_of(L"\\/") + 1);
	folders.push_back(app);
	int count = 0;
	for (const auto& folder : folders) {
		WIN32_FIND_DATAW found{};
		HANDLE handle = FindFirstFileW((folder + L"*").c_str(), &found);
		if (handle == INVALID_HANDLE_VALUE) continue;
		do {
			if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
			if (is_script(found.cFileName) && count++ < 3000) parse_script_file(folder + found.cFileName);
		} while (FindNextFileW(handle, &found));
		FindClose(handle);
	}
}

// 設定項目の一覧に、スクリプトの定義から分かる範囲・初期値・選択肢を書き足す
void add_script_details(const std::string& effect, json& items) {
	load_script_definitions();
	auto found = g_script_items.find(effect);
	if (found == g_script_items.end()) return;
	for (auto& entry : items) {
		auto item = found->second.find(entry.value("item", ""));
		if (item == found->second.end()) continue;
		const ScriptItem& detail = item->second;
		if (detail.has_range) {
			entry["min"] = detail.minimum;
			entry["max"] = detail.maximum;
		}
		if (!detail.default_value.empty()) entry["default"] = detail.default_value;
		if (!detail.choices.empty()) entry["choices"] = detail.choices;
	}
	auto information = g_script_information.find(effect);
	if (information != g_script_information.end() && !information->second.empty()) items.push_back({ {"about", information->second} });
}

json tool_get_effect_items(const json& input) {
	if (!input.contains("effects") || !input["effects"].is_array()) {
		return error("effects (エフェクト名の配列) を指定してください。");
	}
	json result = json::object();
	for (const auto& name : input["effects"]) {
		if (!name.is_string()) continue;
		std::string effect = name.get<std::string>();
		json items = json::array();
		bool found = g_edit->enum_effect_item(to_wide(effect).c_str(), &items, [](void* param, LPCWSTR item, int type) {
			auto& list = *static_cast<json*>(param);
			if (type == EDIT_HANDLE::EFFECT_ITEM_TYPE_SEPARATOR) return;
			list.push_back({ {"item", to_utf8(item)}, {"type", item_type_name(type)} });
		});
		if (found) {
			add_script_details(effect, items);
			result[effect] = items;
		} else {
			result[effect] = error("この名前のエフェクトはありません。環境情報のエフェクト一覧にある名前を正確に指定してください。");
		}
	}
	return result;
}

json tool_get_timeline(const json& input) {
	Scene scene = get_scene();
	int from = input.contains("start") && input["start"].is_number() ? scene.to_frame(input["start"].get<double>()) : 0;
	int to = input.contains("end") && input["end"].is_number() ? scene.to_frame(input["end"].get<double>()) - 1 : INT_MAX;
	int only_layer = input.contains("layer") && input["layer"].is_number_integer() ? input["layer"].get<int>() - 1 : -1;
	bool with_text = true;

	json objects = json::array();
	bool truncated = false;
	bool ok = read_section([&](EDIT_SECTION* edit) {
		for (int layer = 0; layer <= scene.info.layer_max; layer++) {
			if (only_layer >= 0 && layer != only_layer) continue;
			for_each_object(edit, layer, [&](OBJECT_HANDLE object, const OBJECT_LAYER_FRAME& position) {
				if (position.start > to) return false;
				if (position.end < from) return true;
				if (objects.size() >= 400) {
					truncated = true;
					return false;
				}
				json item = describe_object(edit, scene, object);
				if (with_text) {
					if (LPCSTR text = edit->get_object_item_value(object, L"テキスト", L"テキスト")) {
						std::string value = sanitize_utf8(text);
						if (value.size() > 120) value = to_utf8(to_wide(value).substr(0, 40)) + "…";
						item["text"] = value;
					}
				}
				objects.push_back(std::move(item));
				return true;
			});
		}
	});
	if (!ok) return error(kCannotRead);
	json result = { {"objects", objects} };
	if (truncated) result["note"] = "オブジェクトが多い為400件で打ち切りました。start/end/layerで範囲を絞ってください。";
	return result;
}

json tool_get_object_detail(const json& input) {
	if (!input.contains("layer") || !input["layer"].is_number_integer() || !input.contains("time") || !input["time"].is_number()) {
		return error("layer (1始まり) と time (秒) を指定してください。");
	}
	Scene scene = get_scene();
	int layer = input["layer"].get<int>() - 1;
	int frame = scene.to_frame(input["time"].get<double>());
	json result;
	bool ok = read_section([&](EDIT_SECTION* edit) {
		OBJECT_HANDLE object = object_at(edit, layer, frame);
		if (!object) {
			result = error("指定の位置にオブジェクトがありません。get_timelineで位置を確認してください。");
			return;
		}
		result = describe_object(edit, scene, object);
		LPCSTR alias = edit->get_object_alias(object);
		result["alias"] = alias ? sanitize_utf8(alias) : std::string();
	});
	if (!ok) return error(kCannotRead);
	return result;
}

json tool_get_media_info(const json& input) {
	if (!input.contains("files") || !input["files"].is_array()) {
		return error("files (ファイルパスの配列) を指定してください。");
	}
	json result = json::object();
	bool ok = read_section([&](EDIT_SECTION* edit) {
		for (const auto& file : input["files"]) {
			if (!file.is_string()) continue;
			std::string path = file.get<std::string>();
			std::wstring wide = to_wide(path);
			if (GetFileAttributesW(wide.c_str()) == INVALID_FILE_ATTRIBUTES) {
				result[path] = error("ファイルが存在しません。");
				continue;
			}
			MEDIA_INFO info{};
			if (!edit->get_media_info(wide.c_str(), &info, sizeof(info))) {
				result[path] = error("AviUtl2がこのファイルを読み込めないので、タイムラインに置けません。AviUtl2が標準で読めるのは AVI・WAV・BMP・PNG・JPG・GIF だけで、MP4やMOVなどは対応する入力プラグインの導入が必要です。");
				continue;
			}
			result[path] = {
				{"has_video", info.video_track_num > 0},
				{"has_audio", info.audio_track_num > 0},
				{"duration", info.total_time},
				{"width", info.width},
				{"height", info.height},
			};
		}
	});
	if (!ok) return error(kCannotRead);
	return result;
}

json tool_list_directory(const json& input) {
	if (!input.contains("path") || !input["path"].is_string()) {
		return error("path (フォルダのパス) を指定してください。");
	}
	std::wstring folder = to_wide(input["path"].get<std::string>());
	while (!folder.empty() && (folder.back() == L'\\' || folder.back() == L'/')) folder.pop_back();
	WIN32_FIND_DATAW data;
	HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &data);
	if (find == INVALID_HANDLE_VALUE) {
		return error("フォルダを開けません。パスを確認してください。");
	}
	json entries = json::array();
	bool truncated = false;
	do {
		if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
		if (entries.size() >= 500) {
			truncated = true;
			break;
		}
		bool is_folder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		json entry = { {"name", to_utf8(data.cFileName)} };
		if (is_folder) {
			entry["folder"] = true;
		} else {
			entry["size"] = ((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow;
		}
		entries.push_back(std::move(entry));
	} while (FindNextFileW(find, &data));
	FindClose(find);
	json result = { {"path", to_utf8(folder)}, {"entries", entries} };
	if (truncated) result["note"] = "500件で打ち切りました。";
	return result;
}

json tool_list_resources(const json& input) {
	std::string kind = input.value("kind", "");
	std::string filter = input.value("filter", "");
	struct Collector {
		json list = json::array();
		std::string filter;
		void add(LPCWSTR name) {
			std::string value = to_utf8(name);
			if (!filter.empty() && value.find(filter) == std::string::npos) return;
			list.push_back(value);
		}
	} collector;
	collector.filter = filter;
	auto callback = [](void* param, LPCWSTR name) { static_cast<Collector*>(param)->add(name); };

	if (kind == "fonts") {
		g_edit->enum_font_name(&collector, callback);
	} else if (kind == "figures") {
		g_edit->enum_figure_name(&collector, callback);
	} else if (kind == "transitions") {
		g_edit->enum_transition_name(&collector, callback);
	} else if (kind == "scenes") {
		g_edit->enum_scene_name(&collector, [](void* param, LPCWSTR name, int) { static_cast<Collector*>(param)->add(name); });
	} else {
		return error("kind は fonts / figures / transitions / scenes のいずれかを指定してください。");
	}
	json result = { {"kind", kind}, {"names", collector.list} };
	if (collector.list.size() > 300) {
		json head = json::array();
		for (size_t i = 0; i < 300; i++) head.push_back(collector.list[i]);
		result["names"] = head;
		result["note"] = "件数が多い為300件で打ち切りました。filter (部分一致) で絞り込めます。全" + std::to_string(collector.list.size()) + "件。";
	}
	return result;
}

//----------------------------------------------------------------------------
// 編集ツール
//----------------------------------------------------------------------------
struct EditContext {
	EDIT_SECTION* edit;
	Scene scene;
	std::map<std::string, OBJECT_HANDLE> refs;	// この呼び出しの中で作成したオブジェクト
	std::set<OBJECT_HANDLE> created;
};

// 操作対象のオブジェクトを探す。見つからない場合はmessageに理由を入れてnullptrを返す
OBJECT_HANDLE resolve_target(EditContext& context, const json& operation, std::string& message) {
	if (!operation.contains("target") || !operation["target"].is_object()) {
		message = "target を指定してください ({\"ref\":\"...\"} または {\"layer\":番号,\"time\":秒})。";
		return nullptr;
	}
	const json& target = operation["target"];
	if (target.contains("ref") && target["ref"].is_string()) {
		auto found = context.refs.find(target["ref"].get<std::string>());
		if (found == context.refs.end()) {
			message = "ref \"" + target["ref"].get<std::string>() + "\" は同じedit_timeline呼び出しの中でまだ作成されていません。以前の呼び出しで作成したオブジェクトは layer と time で指定してください。";
			return nullptr;
		}
		return found->second;
	}
	if (target.contains("layer") && target["layer"].is_number_integer() && target.contains("time") && target["time"].is_number()) {
		OBJECT_HANDLE object = object_at(context.edit, target["layer"].get<int>() - 1, context.scene.to_frame(target["time"].get<double>()));
		if (!object) message = "指定の位置 (layer/time) にオブジェクトがありません。";
		return object;
	}
	message = "target は {\"ref\":\"...\"} または {\"layer\":番号,\"time\":秒} で指定してください。";
	return nullptr;
}

// values: [{"effect":"標準描画","item":"X","value":"100"}, ...] をオブジェクトに設定する
void apply_values(EditContext& context, OBJECT_HANDLE object, const json& operation, json& result) {
	if (!operation.contains("values")) return;
	if (!operation["values"].is_array()) {
		result["value_errors"].push_back("values は {effect,item,value} の配列で指定してください。");
		return;
	}
	for (const auto& entry : operation["values"]) {
		if (!entry.is_object() || !entry.contains("effect") || !entry.contains("item") || !entry.contains("value")
			|| !entry["effect"].is_string() || !entry["item"].is_string()) {
			result["value_errors"].push_back("values の要素は {effect,item,value} で指定してください: " + entry.dump());
			continue;
		}
		std::string effect = entry["effect"].get<std::string>();
		std::string item = entry["item"].get<std::string>();
		std::string value = normalize_value(item, value_to_string(entry["value"]));
		if (!context.edit->set_object_item_value(object, to_wide(effect).c_str(), to_wide(item).c_str(), value.c_str())) {
			result["value_errors"].push_back(
				"設定出来ませんでした: effect=\"" + effect + "\" item=\"" + item + "\" value=\"" + value
				+ "\" (オブジェクトにそのエフェクトが無いか、項目名か値の形式が違います。get_effect_itemsで項目名を、get_object_detailで値の形式を確認してください)");
		}
	}
}

json operation_create_object(EditContext& context, const json& operation) {
	EDIT_SECTION* edit = context.edit;
	if (!operation.contains("start") || !operation["start"].is_number()) {
		return error("start (開始時間・秒) を指定してください。");
	}
	int start = max(0, context.scene.to_frame(operation["start"].get<double>()));
	int length = 0;
	if (operation.contains("duration") && operation["duration"].is_number()) {
		length = max(1, context.scene.to_frame(operation["duration"].get<double>()));
	}
	bool from_alias = operation.contains("alias") && operation["alias"].is_string();
	bool from_media = operation.contains("media_file") && operation["media_file"].is_string();
	bool from_effect = operation.contains("effect") && operation["effect"].is_string();
	if ((int)from_alias + (int)from_media + (int)from_effect != 1) {
		return error("effect / media_file / alias のいずれか1つを指定してください。");
	}
	if (length == 0 && from_effect) {
		return error("effect から作成する場合は duration (長さ・秒) を指定してください。");
	}

	// レイヤー未指定の場合は重ならない一番上のレイヤーを使う
	int layer;
	if (operation.contains("layer") && operation["layer"].is_number_integer() && operation["layer"].get<int>() >= 1) {
		layer = operation["layer"].get<int>() - 1;
	} else {
		int end = start + (length > 0 ? length : 1) - 1;
		layer = 0;
		while (layer < 1000 && is_occupied(edit, layer, start, end)) layer++;
	}

	OBJECT_HANDLE object = nullptr;
	if (from_alias) {
		object = edit->create_object_from_alias(operation["alias"].get<std::string>().c_str(), layer, start, length);
		if (!object) return error("エイリアスからの作成に失敗しました (既存のオブジェクトに重なっているか、エイリアスデータが不正です)。");
	} else if (from_media) {
		std::wstring file = to_wide(operation["media_file"].get<std::string>());
		if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) return error("メディアファイルが存在しません。");
		if (length == 0) {
			// 長さの指定が無い時は素材の長さにする (本体に任せると、素材の長さに関係なく既定の長さになる)
			MEDIA_INFO info{};
			if (edit->get_media_info(file.c_str(), &info, sizeof(info)) && info.total_time > 0) {
				length = max(1, context.scene.to_frame(info.total_time));
			}
		}
		object = edit->create_object_from_media_file(file.c_str(), layer, start, length);
		if (!object) return error("メディアファイルからの作成に失敗しました。既存のオブジェクトに重なっているか、AviUtl2が読み込めない形式です (get_media_info で読み込めるか確かめられます。標準で読めるのは AVI・WAV・BMP・PNG・JPG・GIF で、MP4やMOVなどは入力プラグインが必要)。");
	} else {
		object = edit->create_object(to_wide(operation["effect"].get<std::string>()).c_str(), layer, start, length);
		if (!object) return error("オブジェクトの作成に失敗しました (既存のオブジェクトに重なっているか、オブジェクトとして作成出来ないエフェクト名です)。");
	}
	context.created.insert(object);
	if (operation.contains("ref") && operation["ref"].is_string()) {
		context.refs[operation["ref"].get<std::string>()] = object;
	}
	if (operation.contains("name") && operation["name"].is_string()) {
		edit->set_object_name(object, to_wide(operation["name"].get<std::string>()).c_str());
	}

	json result = { {"ok", true} };
	apply_values(context, object, operation, result);
	OBJECT_LAYER_FRAME position = edit->get_object_layer_frame(object);
	result["layer"] = position.layer + 1;
	result["start"] = context.scene.to_sec(position.start);
	result["end"] = context.scene.to_sec(position.end + 1);
	result["effects"] = effect_names(edit, object);
	return result;
}

json run_operation(EditContext& context, const json& operation) {
	EDIT_SECTION* edit = context.edit;
	if (!operation.is_object()) return error("操作はオブジェクトで指定してください。");
	std::string op = operation.value("op", "");

	if (op == "create_object") return operation_create_object(context, operation);

	if (op == "set_layer_name") {
		if (!operation.contains("layer") || !operation["layer"].is_number_integer()) return error("layer を指定してください。");
		edit->set_layer_name(operation["layer"].get<int>() - 1, to_wide(operation.value("name", "")).c_str());
		return { {"ok", true} };
	}
	if (op == "set_cursor") {
		if (!operation.contains("time") || !operation["time"].is_number()) return error("time を指定してください。");
		int layer = operation.contains("layer") && operation["layer"].is_number_integer() ? operation["layer"].get<int>() - 1 : context.scene.info.layer;
		edit->set_cursor_layer_frame(layer, context.scene.to_frame(operation["time"].get<double>()));
		return { {"ok", true} };
	}
	if (op == "set_scene") {
		json result = { {"ok", true} };
		if (operation.contains("width") && operation.contains("height") && operation["width"].is_number_integer() && operation["height"].is_number_integer()) {
			int width = operation["width"].get<int>(), height = operation["height"].get<int>();
			if (width < 2 || height < 2 || width > 16384 || height > 16384) return error("width / height が範囲外です。");
			edit->set_scene_size(width, height);
		}
		if (operation.contains("rate") && operation["rate"].is_number_integer()) {
			int rate = operation["rate"].get<int>();
			int scale = operation.contains("scale") && operation["scale"].is_number_integer() ? operation["scale"].get<int>() : 1;
			if (rate < 1 || scale < 1) return error("rate / scale が範囲外です。");
			edit->set_scene_frame_rate(rate, scale);
			// 以降の操作の秒→フレーム変換を新しいフレームレートに合わせる
			context.scene.info.rate = rate;
			context.scene.info.scale = scale;
			context.scene.fps = (double)rate / scale;
			result["note"] = "フレームレートを変更しました。既存オブジェクトのフレーム位置は変わらない為、秒数での位置がずれます。";
		}
		return result;
	}

	// ここから下は対象オブジェクトが必要な操作
	static const std::set<std::string> target_operations = {
		"set_values", "add_effect", "remove_effect", "move_object", "delete_object", "add_keyframe", "set_object_name", "set_length", "replace_with_media",
	};
	if (!target_operations.count(op)) {
		return error("不明な op です: \"" + op + "\"");
	}
	std::string message;
	OBJECT_HANDLE object = resolve_target(context, operation, message);
	if (!object) return error(message);

	if (op == "set_values") {
		json result = { {"ok", true} };
		apply_values(context, object, operation, result);
		return result;
	}
	if (op == "add_effect") {
		if (!operation.contains("effect") || !operation["effect"].is_string()) return error("effect を指定してください。");
		std::string name = operation["effect"].get<std::string>();
		EFFECT_HANDLE effect = edit->create_effect(object, to_wide(name).c_str());
		if (!effect) return error("エフェクト \"" + name + "\" を追加出来ませんでした (名前が違うか、このオブジェクトには追加出来ない種類です)。");
		json result = { {"ok", true} };
		if (operation.contains("values") && operation["values"].is_array()) {
			for (const auto& entry : operation["values"]) {
				if (!entry.is_object() || !entry.contains("item") || !entry["item"].is_string() || !entry.contains("value")) {
					result["value_errors"].push_back("values の要素は {item,value} で指定してください: " + entry.dump());
					continue;
				}
				std::string item = entry["item"].get<std::string>();
				std::string value = normalize_value(item, value_to_string(entry["value"]));
				if (!edit->set_effect_item_value(effect, to_wide(item).c_str(), value.c_str())) {
					result["value_errors"].push_back("設定出来ませんでした: item=\"" + item + "\" value=\"" + value + "\" (get_effect_itemsで項目名を確認してください)");
				}
			}
		}
		result["effects"] = effect_names(edit, object);
		return result;
	}
	if (op == "remove_effect") {
		if (!operation.contains("effect") || !operation["effect"].is_string()) return error("effect を指定してください。");
		EFFECT_HANDLE effect = edit->find_effect(object, to_wide(operation["effect"].get<std::string>()).c_str());
		if (!effect) return error("オブジェクトにそのエフェクトがありません。");
		if (!edit->delete_effect(object, effect)) return error("エフェクトを削除出来ませんでした。");
		return { {"ok", true}, {"effects", effect_names(edit, object)} };
	}
	if (op == "move_object") {
		OBJECT_LAYER_FRAME position = edit->get_object_layer_frame(object);
		int layer = operation.contains("layer") && operation["layer"].is_number_integer() ? operation["layer"].get<int>() - 1 : position.layer;
		int start = operation.contains("start") && operation["start"].is_number() ? max(0, context.scene.to_frame(operation["start"].get<double>())) : position.start;
		if (!edit->move_object(object, layer, start)) return error("移動出来ませんでした (移動先に別のオブジェクトがあります)。");
		return { {"ok", true}, {"object", describe_object(edit, context.scene, object)} };
	}
	if (op == "set_length") {
		if (!operation.contains("duration") || !operation["duration"].is_number()) return error("duration (秒) を指定してください。");
		OBJECT_LAYER_FRAME position = edit->get_object_layer_frame(object);
		int length = max(1, context.scene.to_frame(operation["duration"].get<double>()));
		// 区間数を指定すると終了点の移動になる
		if (!edit->move_object_section(object, edit->get_object_section_num(object), position.start + length - 1)) {
			return error("長さを変更出来ませんでした (後ろのオブジェクトに重なるか、中間点より短くなります)。");
		}
		return { {"ok", true}, {"object", describe_object(edit, context.scene, object)} };
	}
	if (op == "replace_with_media") {
		// 仮の枠 (図形など) を、同じレイヤー・同じ時間・同じ長さのまま素材ファイルに差し替える
		if (!operation.contains("media_file") || !operation["media_file"].is_string()) return error("media_file (素材ファイルのフルパス) を指定してください。");
		if (context.created.count(object)) return error("同じedit_timeline呼び出しの中で作成したオブジェクトは差し替え出来ません。");
		std::wstring file = to_wide(operation["media_file"].get<std::string>());
		if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) return error("メディアファイルが存在しません。");
		// 読み込めない素材の為に枠を消してしまわないよう、先に確かめる
		MEDIA_INFO info{};
		if (!edit->get_media_info(file.c_str(), &info, sizeof(info))) {
			return error("AviUtl2がこのファイルを読み込めないので差し替えていません (元のオブジェクトはそのままです)。標準で読めるのは AVI・WAV・BMP・PNG・JPG・GIF で、MP4やMOVなどは入力プラグインが必要です。");
		}
		OBJECT_LAYER_FRAME position = edit->get_object_layer_frame(object);
		std::string backup;
		if (LPCSTR alias = edit->get_object_alias(object)) backup = alias;
		edit->delete_object(object);
		for (auto it = context.refs.begin(); it != context.refs.end();) {
			it = it->second == object ? context.refs.erase(it) : std::next(it);
		}
		int length = position.end - position.start + 1;
		OBJECT_HANDLE created = edit->create_object_from_media_file(file.c_str(), position.layer, position.start, length);
		if (!created) {
			// 失敗した時は元の枠を戻す
			bool restored = !backup.empty() && edit->create_object_from_alias(backup.c_str(), position.layer, position.start, length);
			return error(restored ? "素材の配置に失敗したので、元のオブジェクトに戻しました。" : "素材の配置に失敗し、元のオブジェクトも戻せませんでした。get_timeline で状態を確認してください。");
		}
		context.created.insert(created);
		if (operation.contains("ref") && operation["ref"].is_string()) context.refs[operation["ref"].get<std::string>()] = created;
		if (operation.contains("name") && operation["name"].is_string()) edit->set_object_name(created, to_wide(operation["name"].get<std::string>()).c_str());
		json result = { {"ok", true} };
		apply_values(context, created, operation, result);
		OBJECT_LAYER_FRAME placed = edit->get_object_layer_frame(created);
		result["layer"] = placed.layer + 1;
		result["start"] = context.scene.to_sec(placed.start);
		result["end"] = context.scene.to_sec(placed.end + 1);
		result["effects"] = effect_names(edit, created);
		result["media"] = { {"width", info.width}, {"height", info.height}, {"duration", info.total_time} };
		return result;
	}
	if (op == "delete_object") {
		if (context.created.count(object)) return error("同じedit_timeline呼び出しの中で作成したオブジェクトは削除出来ません。次の呼び出しで削除してください。");
		edit->delete_object(object);
		for (auto it = context.refs.begin(); it != context.refs.end();) {
			it = it->second == object ? context.refs.erase(it) : std::next(it);
		}
		return { {"ok", true} };
	}
	if (op == "add_keyframe") {
		if (!operation.contains("time") || !operation["time"].is_number()) return error("time (中間点を置く時間・秒) を指定してください。");
		if (!edit->create_object_section(object, context.scene.to_frame(operation["time"].get<double>()))) {
			return error("中間点を追加出来ませんでした (オブジェクトの範囲外か、既に中間点があります)。");
		}
		return { {"ok", true}, {"sections", edit->get_object_section_num(object)} };
	}
	// set_object_name
	edit->set_object_name(object, to_wide(operation.value("name", "")).c_str());
	return { {"ok", true} };
}

json tool_edit_timeline(const json& input) {
	if (!input.contains("operations") || !input["operations"].is_array()) {
		return error("operations (操作の配列) を指定してください。");
	}
	json results = json::array();
	int failed = 0;
	bool ok = edit_section([&](EDIT_SECTION* edit) {
		EditContext context{ edit, get_scene() };
		int index = 0;
		for (const auto& operation : input["operations"]) {
			json result;
			try {
				result = run_operation(context, operation);
			} catch (const std::exception& e) {
				result = error(std::string("操作の形式が不正です: ") + e.what());
			}
			if (result.contains("error") || result.contains("value_errors")) failed++;
			result["index"] = index++;
			results.push_back(std::move(result));
		}
	});
	if (!ok) return error(kCannotEdit);
	json result = { {"results", results} };
	if (failed) {
		result["note"] = std::to_string(failed) + "件の操作に問題がありました。成功した操作は反映済みです。問題のあった操作だけ修正してやり直してください。";
	}
	return result;
}

json tool_output_video(const json& input) {
	if (!input.contains("file") || !input["file"].is_string() || !input.contains("output_plugin") || !input["output_plugin"].is_string()) {
		return error("file (出力ファイルのフルパス) と output_plugin (出力プラグイン名) を指定してください。");
	}
	std::wstring file = to_wide(input["file"].get<std::string>());
	if (GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES) {
		return error("同名のファイルが既に存在します。上書きはしません。別のファイル名を指定してください。");
	}
	if (g_edit->get_edit_state() != EDIT_HANDLE::EDIT_STATE_EDIT) {
		return error("プレビュー再生中かファイル出力中の為、出力を開始出来ません。");
	}
	if (!g_edit->output_file(file.c_str(), to_wide(input["output_plugin"].get<std::string>()).c_str(), nullptr, nullptr)) {
		return error("出力を開始出来ませんでした (出力プラグイン名が違うか、出力出来ない状態です)。出力プラグイン名は環境情報のoutput_pluginの名前を使ってください。");
	}
	return { {"ok", true}, {"note", "出力を開始しました。完了まで時間が掛かります。出力中はプロジェクトを編集出来ません。"} };
}

struct ToolEntry {
	const char* name;
	json (*func)(const json&);
	bool editing;
};

// カットの時間の一覧から、素材を入れる枠 (仮の図形) をまとめて作る
// cuts と beat_grid から、場面の区切りの時間 (秒) を作る。指定が足りない時は message に理由を入れて false
bool collect_cut_times(const json& input, std::vector<double>& times, std::string& message) {
	if (input.contains("cuts") && input["cuts"].is_array()) {
		for (const auto& value : input["cuts"]) if (value.is_number()) times.push_back(value.get<double>());
	}
	// 拍の格子から区切りを作る (曲に合わせて切り替える時。区切りを1個ずつ書かずに済む)
	if (input.contains("beat_grid") && input["beat_grid"].is_object()) {
		const json& grid = input["beat_grid"];
		double interval = grid.contains("beat_interval") && grid["beat_interval"].is_number() ? grid["beat_interval"].get<double>() : 0.0;
		if (interval <= 0 && grid.contains("bpm") && grid["bpm"].is_number() && grid["bpm"].get<double>() > 0) interval = 60.0 / grid["bpm"].get<double>();
		if (interval <= 0.05 || !grid.contains("first_beat") || !grid["first_beat"].is_number() || !grid.contains("ranges") || !grid["ranges"].is_array()) {
			message = "beat_grid には beat_interval (または bpm)・first_beat・ranges ([{start, end, every_beats}]) を指定してください。";
			return false;
		}
		double first_beat = grid["first_beat"].get<double>();
		for (const auto& range : grid["ranges"]) {
			if (!range.is_object() || !range.contains("start") || !range["start"].is_number() || !range.contains("end") || !range["end"].is_number()) continue;
			double start = range["start"].get<double>(), end = range["end"].get<double>();
			double every = (std::clamp)(range.contains("every_beats") && range["every_beats"].is_number() ? range["every_beats"].get<double>() : 4.0, 0.25, 64.0);
			double step = interval * every;
			if (end <= start || (end - start) / step > 5000) continue;
			times.push_back(start);
			times.push_back(end);
			// 区切りは最初の拍から数えた位置に置く (範囲の始まりが拍からずれていても、拍の上で切り替わる)
			for (double time = first_beat + std::ceil((start - first_beat) / step - 1e-6) * step; time < end - step * 0.25; time += step) {
				if (time > start + step * 0.25) times.push_back(time);
			}
		}
	}
	if (times.size() < 2) {
		message = "cuts (場面の区切りの時間・秒の配列。最初の場面の開始と最後の場面の終了を含めて2個以上) か beat_grid を指定してください。";
		return false;
	}
	std::sort(times.begin(), times.end());
	// ほぼ同じ時間の区切りは1つにまとめる
	times.erase(std::unique(times.begin(), times.end(), [](double a, double b) { return std::abs(a - b) < 0.02; }), times.end());
	return true;
}

json tool_create_cut_slots(const json& input) {
	std::vector<double> times;
	std::string message;
	if (!collect_cut_times(input, times, message)) return error(message);
	int layer_a = input.value("layer", 1) - 1;
	int layer_b = input.contains("second_layer") && input["second_layer"].is_number_integer() ? input["second_layer"].get<int>() - 1 : layer_a + 1;
	if (layer_a < 0 || layer_b < 0) return error("layer は1以上で指定してください。");
	int number = input.value("first_number", 1);
	int created = 0;
	json skipped = json::array();
	bool ok = edit_section([&](EDIT_SECTION* edit) {
		Scene scene = get_scene();
		for (size_t i = 0; i + 1 < times.size(); i++, number++) {
			int start = max(0, scene.to_frame(times[i]));
			int end = scene.to_frame(times[i + 1]) - 1;
			if (end < start) continue;	// 1フレームに満たない場面は作らない
			// 隣り合う場面を2つのレイヤーに交互に置く (後で重ねて切り替え効果を付けられるように)
			int layer = (i % 2 == 0) ? layer_a : layer_b;
			if (is_occupied(edit, layer, start, end)) {
				skipped.push_back(scene.to_sec(start));
				continue;
			}
			OBJECT_HANDLE object = edit->create_object(L"図形", layer, start, end - start + 1);
			if (!object) {
				skipped.push_back(scene.to_sec(start));
				continue;
			}
			edit->set_object_item_value(object, L"図形", L"図形の種類", "背景");
			edit->set_object_item_value(object, L"図形", L"色", (i % 2 == 0) ? "2b2f3a" : "3d4354");
			edit->set_object_name(object, (L"素材枠: カット" + std::to_wstring(number)).c_str());
			created++;
		}
	});
	if (!ok) return error(kCannotEdit);
	json result = { {"created", created}, {"layers", { layer_a + 1, layer_b + 1 }} };
	if (!skipped.empty()) {
		result["skipped_starts"] = skipped;
		result["note"] = "既にオブジェクトがある時間は作っていません (skipped_starts)。";
	}
	return result;
}

// folder が指定されていて file がファイル名だけの時は、フルパスに直す
std::string resolve_material_path(const json& input, const std::string& file) {
	if (!input.contains("folder") || !input["folder"].is_string()) return file;
	if (file.size() >= 2 && (file[1] == ':' || (file[0] == '\\' && file[1] == '\\'))) return file;
	std::string folder = input["folder"].get<std::string>();
	while (!folder.empty() && (folder.back() == '\\' || folder.back() == '/')) folder.pop_back();
	return folder + "\\" + file;
}

// エイリアスを [Object.N] の節に分ける (先頭の [Object] は含めない)
struct AliasSection { std::string name; std::vector<std::pair<std::string, std::string>> values; };
std::vector<AliasSection> parse_alias_sections(const std::string& alias) {
	std::vector<AliasSection> sections;
	bool in_effect = false;
	size_t at = 0;
	while (at < alias.size()) {
		size_t stop = alias.find('\n', at);
		std::string line = alias.substr(at, stop == std::string::npos ? std::string::npos : stop - at);
		at = stop == std::string::npos ? alias.size() : stop + 1;
		while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
		if (line.empty()) continue;
		if (line[0] == '[') {
			in_effect = line.rfind("[Object.", 0) == 0;
			if (in_effect) sections.push_back({});
			continue;
		}
		if (!in_effect) continue;
		size_t equal = line.find('=');
		if (equal == std::string::npos) continue;
		std::string key = line.substr(0, equal), value = line.substr(equal + 1);
		if (key == "effect.name") sections.back().name = value;
		else sections.back().values.push_back({ key, value });
	}
	return sections;
}

// 入力と出力 (描画・再生) 以外の、後から付けたフィルタ効果か
bool is_extra_effect(const std::vector<AliasSection>& sections, size_t index) {
	static const std::set<std::string> kOutputs = { "標準描画", "拡張描画", "映像再生", "音声再生", "パーティクル出力" };
	return index > 0 && !sections[index].name.empty() && !kOutputs.count(sections[index].name);
}

// 枠に付いていたフィルタ効果を、置いた素材へ引き継ぐ。引き継いだ効果の名前を返す
json carry_effects(EDIT_SECTION* edit, OBJECT_HANDLE object, const std::string& old_alias, json& problems) {
	json carried = json::array();
	std::vector<AliasSection> sections = parse_alias_sections(old_alias);
	std::map<std::string, int> seen;
	for (size_t i = 0; i < sections.size(); i++) {
		if (!is_extra_effect(sections, i)) continue;
		const AliasSection& section = sections[i];
		int index = seen[section.name]++;
		if (!edit->create_effect(object, to_wide(section.name).c_str())) {
			problems.push_back("枠の効果を引き継げませんでした: " + section.name);
			continue;
		}
		std::wstring target = to_wide(section.name) + (index > 0 ? L":" + std::to_wstring(index) : L"");
		for (const auto& [key, value] : section.values) edit->set_object_item_value(object, target.c_str(), to_wide(key).c_str(), value.c_str());
		carried.push_back(section.name);
	}
	return carried;
}

// 素材1件を、画面を埋める大きさ・動き付きで配置する。失敗時は {"error": ...} を返す
int ease_flag(const std::string& ease);

json place_item(EditContext& context, const json& item) {
	EDIT_SECTION* edit = context.edit;
	const double scene_width = context.scene.info.width, scene_height = context.scene.info.height;
	json result = json::object();
	if (!item.is_object() || !item.contains("file") || !item["file"].is_string()) {
		return error("file (素材ファイルのフルパス) を指定してください。");
	}
	std::wstring file = to_wide(item["file"].get<std::string>());
	if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) {
		return error("ファイルが存在しません。");
	}
	MEDIA_INFO info{};
	if (!edit->get_media_info(file.c_str(), &info, sizeof(info)) || info.video_track_num <= 0 || info.width <= 0 || info.height <= 0) {
		return error("AviUtl2がこのファイルを映像として読み込めません (MP4やMOVなどは入力プラグインが必要です)。");
	}
	bool is_video = info.total_time > 0;

	// 置く場所: 既存のオブジェクト (枠) と差し替えるか、layer / start / duration で新しく置く
	int layer = 0, start = 0, length = 0;
	OBJECT_HANDLE old = nullptr;
	std::string backup;
	if (item.contains("target")) {
		std::string message;
		old = resolve_target(context, item, message);
		if (!old) {
			return error(message);
		}
		if (context.created.count(old)) {
			return error("この呼び出しの中で既に素材を置いた場所です。同じ枠を2回指定していないか確認してください。");
		}
		OBJECT_LAYER_FRAME position = edit->get_object_layer_frame(old);
		layer = position.layer;
		start = position.start;
		length = position.end - position.start + 1;
		if (LPCSTR alias = edit->get_object_alias(old)) backup = alias;
	} else {
		if (!item.contains("start") || !item["start"].is_number() || !item.contains("duration") || !item["duration"].is_number()
			|| !item.contains("layer") || !item["layer"].is_number_integer() || item["layer"].get<int>() < 1) {
			return error("target (差し替える枠) か、layer・start・duration を指定してください。");
		}
		layer = item["layer"].get<int>() - 1;
		start = max(0, context.scene.to_frame(item["start"].get<double>()));
		length = max(1, context.scene.to_frame(item["duration"].get<double>()));
		if (is_occupied(edit, layer, start, start + length - 1)) {
			return error("その場所には既にオブジェクトがあります。差し替える場合は target で指定してください。");
		}
	}
	if (old) edit->delete_object(old);
	OBJECT_HANDLE object = edit->create_object_from_media_file(file.c_str(), layer, start, length);
	if (!object) {
		bool restored = old && !backup.empty() && edit->create_object_from_alias(backup.c_str(), layer, start, length);
		return error(restored ? "素材の配置に失敗したので、元のオブジェクトに戻しました。" : "素材の配置に失敗しました。");
	}
	context.created.insert(object);

	// 位置・拡大率・回転を持つエフェクト (写真は標準描画、動画は映像再生)
	const wchar_t* draw = L"標準描画";
	if (!edit->set_object_item_value(object, draw, L"X", "0.00")) draw = L"映像再生";
	auto set = [&](const wchar_t* name, const std::string& value) {
		if (!edit->set_object_item_value(object, draw, name, value.c_str())) result["value_errors"].push_back("設定出来ませんでした: " + to_utf8(name) + "=" + value);
	};
	auto number = [](double value) {
		char text[32];
		snprintf(text, sizeof(text), "%.2f", value);
		return std::string(text);
	};
	int ease = ease_flag(item.value("ease", "out"));
	if (ease < 0) {
		result["value_errors"].push_back("ease は none / in / out / in_out のどれかです。out (減速) で配置しました。");
		ease = 2;
	}
	auto moving = [&](double from, double to) {
		return std::abs(from - to) < 0.005 ? number(from) : number(from) + "," + number(to) + ",直線移動," + std::to_string(ease);
	};

	// 縦向きに撮った写真は本体では横倒しで置かれるので回す (動画は読み込みの時点で正しい向き)
	int rotation = 0;
	if (item.contains("rotation") && item["rotation"].is_number()) rotation = ((item["rotation"].get<int>() % 360) + 360) % 360;
	else if (!is_video) rotation = media::photo_rotation(file);
	double width = info.width, height = info.height;
	if (rotation == 90 || rotation == 270) std::swap(width, height);
	if (rotation) set(L"Z軸回転", number(rotation));

	// 画面を埋める (cover) か、全体を見せる (contain) 拡大率
	bool contain = item.value("fit", "cover") == "contain";
	double base = contain ? min(scene_width / width, scene_height / height) : max(scene_width / width, scene_height / height);
	std::string motion = item.value("motion", "none");
	double amount = (std::clamp)(item.contains("amount") && item["amount"].is_number() ? item["amount"].get<double>() : 10.0, 1.0, 100.0) / 100.0;
	double scale_from = base, scale_to = base;
	if (motion == "zoom_in") scale_to = base * (1.0 + amount);
	else if (motion == "zoom_out") scale_from = base * (1.0 + amount);
	else if (motion.rfind("pan_", 0) == 0) scale_from = scale_to = base * (1.0 + amount);	// 動かす余地を作る
	else if (motion != "none") result["value_errors"].push_back("motion \"" + motion + "\" は使えません (none / zoom_in / zoom_out / pan_left / pan_right / pan_up / pan_down)。動き無しで配置しました。");

	// はみ出す分のうち、どこを見せるか (focus_x, focus_y は素材の中の位置。0=左/上、1=右/下)
	double smallest = min(scale_from, scale_to);
	double overflow_x = max(0.0, width * smallest - scene_width), overflow_y = max(0.0, height * smallest - scene_height);
	double focus_x = (std::clamp)(item.contains("focus_x") && item["focus_x"].is_number() ? item["focus_x"].get<double>() : 0.5, 0.0, 1.0);
	double focus_y = (std::clamp)(item.contains("focus_y") && item["focus_y"].is_number() ? item["focus_y"].get<double>() : 0.5, 0.0, 1.0);
	double x_from = (0.5 - focus_x) * overflow_x, y_from = (0.5 - focus_y) * overflow_y;
	double x_to = x_from, y_to = y_from;
	if (motion == "pan_left" || motion == "pan_right") {
		// 余地の範囲で端から端へ流す
		double travel = min(overflow_x / 2.0, scene_width * amount / 2.0);
		x_from = motion == "pan_left" ? travel : -travel;
		x_to = -x_from;
	} else if (motion == "pan_up" || motion == "pan_down") {
		double travel = min(overflow_y / 2.0, scene_height * amount / 2.0);
		y_from = motion == "pan_up" ? travel : -travel;
		y_to = -y_from;
	}
	set(L"拡大率", moving(scale_from * 100.0, scale_to * 100.0));
	set(L"X", moving(x_from, x_to));
	set(L"Y", moving(y_from, y_to));

	// 動画は使う区間の始まりを指定する (素材の長さを超える場合は手前にずらす)
	if (is_video) {
		double clip_start = max(0.0, item.contains("clip_start") && item["clip_start"].is_number() ? item["clip_start"].get<double>() : 0.0);
		double needed = length / context.scene.fps;
		if (clip_start + needed > info.total_time) {
			clip_start = max(0.0, info.total_time - needed);
			if (needed > info.total_time) result["note"] = "素材の長さ (" + number(info.total_time) + "秒) が場面より短いので、途中から最後のフレームで止まります。";
		}
		char text[32];
		snprintf(text, sizeof(text), "%.3f", clip_start);
		if (!edit->set_object_item_value(object, L"動画ファイル", L"再生位置", text)) result["value_errors"].push_back("再生位置を設定出来ませんでした。");
		result["clip_start"] = std::round(clip_start * 1000.0) / 1000.0;
	}
	if (item.contains("name") && item["name"].is_string()) edit->set_object_name(object, to_wide(item["name"].get<std::string>()).c_str());
	// 枠に先に付けてあった演出 (ぼかし・揺れ・フェードなど) は、素材に引き継ぐ
	if (!backup.empty() && item.value("keep_effects", true)) {
		json problems = json::array();
		json carried = carry_effects(edit, object, backup, problems);
		if (!carried.empty()) result["carried_effects"] = carried;
		for (const auto& problem : problems) result["value_errors"].push_back(problem);
	}

	result["ok"] = true;
	result["layer"] = layer + 1;
	result["start"] = context.scene.to_sec(start);
	result["end"] = context.scene.to_sec(start + length);
	return result;
}

// 件数が多いので、成功した分は件数だけ、問題があった分だけ詳細を返す
json summarize_placements(const json& results, const char* count_key) {
	int failed = 0;
	json problems = json::array();
	for (const auto& entry : results) {
		if (entry.contains("error") || entry.contains("value_errors")) failed++;
		if (entry.contains("error") || entry.contains("value_errors") || entry.contains("note")) problems.push_back(entry);
	}
	json result = { {count_key, (int)results.size() - failed} };
	if (!problems.empty()) result["problems"] = problems;
	if (failed) result["note"] = std::to_string(failed) + "件に問題がありました (problems)。成功した分は反映済みです。";
	return result;
}

// 素材を、画面を埋める大きさ・動き付きでまとめて配置する
json tool_place_materials(const json& input) {
	if (!input.contains("items") || !input["items"].is_array() || input["items"].empty()) {
		return error("items (配置する素材の配列) を指定してください。");
	}
	json results = json::array();
	bool ok = edit_section([&](EDIT_SECTION* edit) {
		EditContext context{ edit, get_scene() };
		int index = 0;
		for (const auto& item : input["items"]) {
			json result;
			try {
				json resolved = item;
				if (resolved.is_object() && resolved.contains("file") && resolved["file"].is_string()) {
					resolved["file"] = resolve_material_path(input, resolved["file"].get<std::string>());
				}
				result = place_item(context, resolved);
			} catch (const std::exception& e) {
				result = error(std::string("指定の形式が不正です: ") + e.what());
			}
			result["index"] = index++;
			results.push_back(std::move(result));
		}
	});
	if (!ok) return error(kCannotEdit);
	return summarize_placements(results, "placed");
}

// 空いている枠 (仮の図形) を全部、渡された素材で埋める。素材は順番に繰り返し使い、
// 動画は使う度に別の瞬間を、写真は使う度に別の動きを割り当てる
json tool_fill_empty_slots(const json& input) {
	if (!input.contains("materials") || !input["materials"].is_array() || input["materials"].empty()) {
		return error("materials (使う素材の配列) を指定してください。");
	}
	std::vector<int> layers;
	if (input.contains("layers") && input["layers"].is_array()) {
		for (const auto& value : input["layers"]) if (value.is_number_integer() && value.get<int>() >= 1) layers.push_back(value.get<int>() - 1);
	}
	if (layers.empty()) layers = { 0, 1 };
	// 枠とみなす図形の色 (create_cut_slots が作る色に加えて、指定があればその色も)
	std::set<std::string> colors = { "2b2f3a", "3d4354" };
	if (input.contains("colors") && input["colors"].is_array()) {
		for (const auto& value : input["colors"]) if (value.is_string()) colors.insert(normalize_value("色", value.get<std::string>()));
	}
	struct Material {
		json base;			// file / focus_x / focus_y
		bool video = false;
		double duration = 0;
		std::vector<std::pair<double, double>> ranges;	// 動画の使ってよい区間
		int uses = 0;
	};
	std::vector<Material> materials;
	json unreadable = json::array();
	json results = json::array();
	int found = 0;
	bool ok = edit_section([&](EDIT_SECTION* edit) {
		EditContext context{ edit, get_scene() };
		for (const auto& entry : input["materials"]) {
			Material material;
			if (entry.is_string()) material.base = { {"file", entry.get<std::string>()} };
			else if (entry.is_object() && entry.contains("file") && entry["file"].is_string()) {
				material.base = { {"file", entry["file"]} };
				for (const char* key : { "focus_x", "focus_y", "fit", "ease" }) if (entry.contains(key)) material.base[key] = entry[key];
				if (entry.contains("clip_ranges") && entry["clip_ranges"].is_array()) {
					for (const auto& range : entry["clip_ranges"]) {
						if (range.is_array() && range.size() == 2 && range[0].is_number() && range[1].is_number() && range[1].get<double>() > range[0].get<double>()) {
							material.ranges.push_back({ range[0].get<double>(), range[1].get<double>() });
						}
					}
				}
			} else continue;
			material.base["file"] = resolve_material_path(input, material.base["file"].get<std::string>());
			std::string path = material.base["file"].get<std::string>();
			std::wstring file = to_wide(path);
			MEDIA_INFO info{};
			if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES || !edit->get_media_info(file.c_str(), &info, sizeof(info)) || info.video_track_num <= 0 || info.width <= 0) {
				unreadable.push_back(path);
				continue;
			}
			material.video = info.total_time > 0;
			material.duration = info.total_time;
			materials.push_back(std::move(material));
		}
		if (materials.empty()) return;

		// 空いている枠を集める
		struct Slot { int layer, start, end; };
		std::vector<Slot> slots;
		for (int layer : layers) {
			for_each_object(edit, layer, [&](OBJECT_HANDLE object, const OBJECT_LAYER_FRAME& position) {
				LPCSTR kind = edit->get_object_item_value(object, L"図形", L"図形の種類");
				if (!kind || std::string(kind) != "背景") return true;
				LPCWSTR name = edit->get_object_name(object);
				LPCSTR color = edit->get_object_item_value(object, L"図形", L"色");
				bool named = name && wcsncmp(name, L"素材枠", 3) == 0;
				// start / end の指定がある時は、その時間の中で始まる枠だけ
				double begins = position.start / context.scene.fps;
				if (input.contains("start") && input["start"].is_number() && begins < input["start"].get<double>() - 0.02) return true;
				if (input.contains("end") && input["end"].is_number() && begins >= input["end"].get<double>() - 0.02) return true;
				if (named || (color && colors.count(color))) slots.push_back({ position.layer, position.start, position.end });
				return true;
			});
		}
		std::sort(slots.begin(), slots.end(), [](const Slot& x, const Slot& y) { return x.start < y.start; });
		found = (int)slots.size();

		static const char* kPhotoMotions[] = { "zoom_in", "zoom_out", "zoom_in", "pan_right", "zoom_out", "zoom_in", "pan_left", "zoom_out" };
		size_t cursor = 0;
		int last = -1, index = 0;
		for (const Slot& slot : slots) {
			double seconds = (slot.end - slot.start + 1) / context.scene.fps;
			// 同じ素材が続かないように順番に回す
			int choice = (int)(cursor++ % materials.size());
			if (choice == last && materials.size() > 1) choice = (int)(cursor++ % materials.size());
			last = choice;
			Material& material = materials[choice];
			int use = material.uses++;
			json item = material.base;
			item["target"] = { {"layer", slot.layer + 1}, {"time", (slot.start + 0.25) / context.scene.fps} };
			if (material.video) {
				// 使う度に別の瞬間から始める (黄金比でずらすと、少ない回数でも全体に散らばる)
				double position = std::fmod(0.17 + use * 0.6180339887, 1.0);
				double from = 0, to = material.duration;
				if (!material.ranges.empty()) {
					from = material.ranges[use % material.ranges.size()].first;
					to = (std::min)(material.duration, material.ranges[use % material.ranges.size()].second);
				}
				item["clip_start"] = from + position * (std::max)(0.0, to - from - seconds);
				item["motion"] = use % 2 == 0 ? "zoom_in" : "none";
				item["amount"] = 6;
			} else {
				item["motion"] = kPhotoMotions[use % 8];
				// 短い場面ほど大きく動かして勢いを出す
				item["amount"] = seconds < 0.5 ? 28 : seconds < 1.5 ? 16 : 9;
			}
			json result;
			try {
				result = place_item(context, item);
			} catch (const std::exception& e) {
				result = error(std::string("配置に失敗しました: ") + e.what());
			}
			result["index"] = index++;
			result["slot_start"] = context.scene.to_sec(slot.start);
			results.push_back(std::move(result));
		}
	});
	if (!ok) return error(kCannotEdit);
	if (materials.empty()) {
		json result = error("AviUtl2が読み込める素材が1つもありません (MP4やMOVなどは入力プラグインが必要です)。");
		result["unreadable"] = unreadable;
		return result;
	}
	json result = summarize_placements(results, "filled");
	result["empty_slots_found"] = found;
	if (found == 0) result["note"] = "空いている枠が見つかりませんでした。枠のあるレイヤーを layers で、枠の図形の色を colors で指定してください (get_timeline と get_object_detail で確認出来ます)。";
	json uses = json::object();
	for (const auto& material : materials) uses[material.base["file"].get<std::string>()] = material.uses;
	result["uses"] = uses;
	if (!unreadable.empty()) result["unreadable"] = unreadable;
	return result;
}

// 動きの緩急 (移動の指定の4番目: 0=等速 / 1=加速 / 2=減速 / 3=加速して減速)
int ease_flag(const std::string& ease) {
	if (ease == "in") return 1;
	if (ease == "out") return 2;
	if (ease == "in_out") return 3;
	if (ease == "none") return 0;
	return -1;
}

// 条件に合うオブジェクトすべてに、同じ効果・設定値・緩急・フラッシュをまとめて付ける
json tool_apply_to_objects(const json& input) {
	std::set<std::string> kinds;
	if (input.contains("kinds") && input["kinds"].is_array()) {
		for (const auto& value : input["kinds"]) if (value.is_string()) kinds.insert(value.get<std::string>());
	}
	if (kinds.empty()) kinds = { "動画ファイル", "画像ファイル" };
	bool any_kind = kinds.count("*") > 0;
	std::vector<int> layers;
	if (input.contains("layers") && input["layers"].is_array()) {
		for (const auto& value : input["layers"]) if (value.is_number_integer() && value.get<int>() >= 1) layers.push_back(value.get<int>() - 1);
	}
	auto number_or = [&](const char* key, double fallback) {
		return input.contains(key) && input[key].is_number() ? input[key].get<double>() : fallback;
	};
	double range_start = number_or("start", 0.0), range_end = number_or("end", 1e12);
	double min_duration = number_or("min_duration", 0.0), max_duration = number_or("max_duration", 1e12);
	std::vector<double> at_times;
	if (input.contains("at_times") && input["at_times"].is_array()) {
		for (const auto& value : input["at_times"]) if (value.is_number()) at_times.push_back(value.get<double>());
	}
	int ease = -1;
	if (input.contains("ease") && input["ease"].is_string()) {
		ease = ease_flag(input["ease"].get<std::string>());
		if (ease < 0) return error("ease は none / in / out / in_out のどれかで指定してください。");
	}
	bool has_flash = input.contains("flash") && input["flash"].is_object();
	int flash_layer = -1;
	if (has_flash) {
		const json& flash = input["flash"];
		if (!flash.contains("layer") || !flash["layer"].is_number_integer() || flash["layer"].get<int>() < 1) return error("flash には layer (フラッシュを置くレイヤー。素材より上の空いているレイヤー) を指定してください。");
		flash_layer = flash["layer"].get<int>() - 1;
	}
	bool has_work = ease >= 0 || has_flash
		|| (input.contains("add_effects") && input["add_effects"].is_array() && !input["add_effects"].empty())
		|| (input.contains("set_values") && input["set_values"].is_array() && !input["set_values"].empty())
		|| (input.contains("remove_effects") && input["remove_effects"].is_array() && !input["remove_effects"].empty());
	bool dry_run = input.value("dry_run", false) || !has_work;

	int matched = 0, changed = 0, effects_added = 0, values_set = 0, eased = 0, flashes = 0, flashes_skipped = 0;
	std::map<std::string, int> errors;
	std::map<std::string, int> matched_kinds;
	auto run = [&](EDIT_SECTION* edit) {
		Scene scene = get_scene();
		if (layers.empty()) for (int layer = 0; layer <= scene.info.layer_max; layer++) layers.push_back(layer);
		struct Match { OBJECT_HANDLE object; OBJECT_LAYER_FRAME position; };
		std::vector<Match> matches;
		for (int layer : layers) {
			if (layer == flash_layer) continue;
			for_each_object(edit, layer, [&](OBJECT_HANDLE object, const OBJECT_LAYER_FRAME& position) {
				double start = position.start / scene.fps, seconds = (position.end - position.start + 1) / scene.fps;
				if (start < range_start - 0.5 / scene.fps || start >= range_end) return true;
				if (seconds < min_duration || seconds > max_duration) return true;
				if (!at_times.empty()) {
					bool close = false;
					for (double time : at_times) if (std::abs(time - start) <= 1.5 / scene.fps) close = true;
					if (!close) return true;
				}
				std::vector<std::string> names = effect_names(edit, object);
				if (names.empty() || (!any_kind && !kinds.count(names[0]))) return true;
				matched_kinds[names[0]]++;
				matches.push_back({ object, position });
				return true;
			});
		}
		matched = (int)matches.size();
		if (dry_run) return;
		for (const Match& match : matches) {
			OBJECT_HANDLE object = match.object;
			bool touched = false;
			if (input.contains("remove_effects") && input["remove_effects"].is_array()) {
				for (const auto& value : input["remove_effects"]) {
					if (!value.is_string()) continue;
					EFFECT_HANDLE effect = edit->find_effect(object, to_wide(value.get<std::string>()).c_str());
					if (effect && edit->delete_effect(object, effect)) touched = true;
				}
			}
			if (input.contains("add_effects") && input["add_effects"].is_array()) {
				for (const auto& entry : input["add_effects"]) {
					if (!entry.is_object() || !entry.contains("effect") || !entry["effect"].is_string()) {
						errors["add_effects の要素は {effect, values} で指定してください。"]++;
						continue;
					}
					std::string name = entry["effect"].get<std::string>();
					// 既に付いている時は増やさず、設定値だけ更新する (同じ依頼を繰り返しても重ならない)
					EFFECT_HANDLE effect = edit->find_effect(object, to_wide(name).c_str());
					if (!effect) {
						effect = edit->create_effect(object, to_wide(name).c_str());
						if (!effect) {
							errors["エフェクト \"" + name + "\" を追加出来ませんでした (名前が違うか、このオブジェクトには追加出来ない種類です)。"]++;
							continue;
						}
						effects_added++;
					}
					touched = true;
					if (!entry.contains("values") || !entry["values"].is_array()) continue;
					for (const auto& value : entry["values"]) {
						if (!value.is_object() || !value.contains("item") || !value["item"].is_string() || !value.contains("value")) continue;
						std::string item = value["item"].get<std::string>();
						std::string text = normalize_value(item, value_to_string(value["value"]));
						if (edit->set_effect_item_value(effect, to_wide(item).c_str(), text.c_str())) values_set++;
						else errors["設定出来ませんでした: effect=\"" + name + "\" item=\"" + item + "\" value=\"" + text + "\""]++;
					}
				}
			}
			if (input.contains("set_values") && input["set_values"].is_array()) {
				for (const auto& value : input["set_values"]) {
					if (!value.is_object() || !value.contains("effect") || !value["effect"].is_string() || !value.contains("item") || !value["item"].is_string() || !value.contains("value")) {
						errors["set_values の要素は {effect, item, value} で指定してください。"]++;
						continue;
					}
					std::string name = value["effect"].get<std::string>(), item = value["item"].get<std::string>();
					std::string text = normalize_value(item, value_to_string(value["value"]));
					if (edit->set_object_item_value(object, to_wide(name).c_str(), to_wide(item).c_str(), text.c_str())) {
						values_set++;
						touched = true;
					} else if (!value.value("optional", false)) {
						errors["設定出来ませんでした: effect=\"" + name + "\" item=\"" + item + "\" value=\"" + text + "\" (そのエフェクトが無いオブジェクトか、項目名・値の形式が違います)"]++;
					}
				}
			}
			if (ease >= 0) {
				// 位置・拡大率などの「開始,終了,直線移動,N」の N を書き換える
				LPCSTR alias = edit->get_object_alias(object);
				std::string text = alias ? alias : "";
				std::string effect;
				bool any = false;
				size_t at = 0;
				while (at < text.size()) {
					size_t stop = text.find('\n', at);
					if (stop == std::string::npos) stop = text.size();
					std::string line = text.substr(at, stop - at);
					at = stop + 1;
					if (!line.empty() && line.back() == '\r') line.pop_back();
					if (line.rfind("effect.name=", 0) == 0) { effect = line.substr(12); continue; }
					size_t equal = line.find('=');
					static const std::string kLinear = ",直線移動,";
					size_t mode = line.rfind(kLinear);
					if (equal == std::string::npos || mode == std::string::npos || mode < equal || effect.empty()) continue;
					std::string tail = line.substr(mode + kLinear.size());
					if (tail.size() != 1 || tail[0] < '0' || tail[0] > '3' || tail[0] - '0' == ease) continue;
					std::string value = line.substr(equal + 1, mode - equal - 1) + kLinear + std::to_string(ease);
					if (edit->set_object_item_value(object, to_wide(effect).c_str(), to_wide(line.substr(0, equal)).c_str(), value.c_str())) any = true;
				}
				if (any) { eased++; touched = true; }
			}
			if (has_flash) {
				const json& flash = input["flash"];
				int length = (std::max)(2, scene.to_frame(flash.contains("duration") && flash["duration"].is_number() ? flash["duration"].get<double>() : 0.2));
				length = (std::min)(length, match.position.end - match.position.start + 1);
				OBJECT_HANDLE created = nullptr;
				if (!is_occupied(edit, flash_layer, match.position.start, match.position.start + length - 1)) {
					created = edit->create_object(L"図形", flash_layer, match.position.start, length);
				}
				if (!created) {
					flashes_skipped++;
				} else {
					std::string color = normalize_value("色", flash.value("color", "ffffff"));
					edit->set_object_item_value(created, L"図形", L"図形の種類", "背景");
					edit->set_object_item_value(created, L"図形", L"色", color.c_str());
					// 一気に抜けて余韻を残す (減速)
					edit->set_object_item_value(created, L"標準描画", L"透明度", "0.00,100.00,直線移動,2");
					edit->set_object_name(created, L"フラッシュ");
					flashes++;
				}
			}
			if (touched) changed++;
		}
	};
	bool ok = dry_run ? read_section([&](EDIT_SECTION* edit) { run(edit); }) : edit_section([&](EDIT_SECTION* edit) { run(edit); });
	if (!ok) return error(dry_run ? kCannotRead : kCannotEdit);
	json result = { {"matched", matched}, {"matched_kinds", matched_kinds} };
	if (dry_run) {
		result["note"] = has_work ? "dry_run なので何も変えていません。" : "付けるものが指定されていないので、条件に合う数だけを返しました。";
		return result;
	}
	result["changed"] = changed;
	if (effects_added) result["effects_added"] = effects_added;
	if (values_set) result["values_set"] = values_set;
	if (ease >= 0) result["eased"] = eased;
	if (has_flash) {
		result["flashes_created"] = flashes;
		if (flashes_skipped) result["flashes_skipped"] = flashes_skipped;
	}
	if (matched == 0) result["note"] = "条件に合うオブジェクトがありません。kinds (オブジェクトの先頭のエフェクト名)・layers・start・end を見直してください。";
	if (!errors.empty()) {
		json list = json::array();
		for (const auto& [message, count] : errors) {
			if (list.size() >= 8) break;
			list.push_back({ {"message", message}, {"count", count} });
		}
		result["errors"] = list;
	}
	return result;
}

// 既にある場面の切り替え (オブジェクトの境目) を、近くの拍へ寄せる
json tool_snap_cuts_to_beats(const json& input) {
	auto number_or = [&](const char* key, double fallback) {
		return input.contains(key) && input[key].is_number() ? input[key].get<double>() : fallback;
	};
	double interval = number_or("beat_interval", 0.0);
	if (interval <= 0 && input.contains("bpm") && input["bpm"].is_number() && input["bpm"].get<double>() > 0) interval = 60.0 / input["bpm"].get<double>();
	if (interval <= 0.05) return error("beat_interval (拍の間隔・秒) か bpm を指定してください (analyze_music の結果を使います)。");
	if (!input.contains("first_beat") || !input["first_beat"].is_number()) return error("first_beat (最初の拍の時間・秒) を指定してください (analyze_music の first_beat か bar_start)。");
	double first_beat = input["first_beat"].get<double>();
	double subdivision = (std::clamp)(number_or("subdivision", 1.0), 0.25, 8.0);
	double step = interval / subdivision;
	double max_shift = (std::clamp)(number_or("max_shift", 0.2), 0.0, 2.0);
	double range_start = number_or("start", 0.0), range_end = number_or("end", 1e12);
	std::vector<int> layers;
	if (input.contains("layers") && input["layers"].is_array()) {
		for (const auto& value : input["layers"]) if (value.is_number_integer() && value.get<int>() >= 1) layers.push_back(value.get<int>() - 1);
	}
	if (layers.empty()) layers = { 0, 1 };
	bool dry_run = input.value("dry_run", false);

	struct Item { OBJECT_HANDLE object; int layer, start, end; std::string alias; std::wstring name; int new_start = 0, new_end = 0; };
	std::vector<Item> items;
	int boundaries = 0, moved_boundaries = 0, changed = 0, failed = 0, kept_far = 0, collisions = 0;
	double largest = 0;
	auto run = [&](EDIT_SECTION* edit) {
		Scene scene = get_scene();
		for (int layer : layers) {
			for_each_object(edit, layer, [&](OBJECT_HANDLE object, const OBJECT_LAYER_FRAME& position) {
				double start = position.start / scene.fps;
				if (start < range_start - 0.5 / scene.fps || start >= range_end) return true;
				items.push_back({ object, layer, position.start, position.end });
				return true;
			});
		}
		// 境目 (開始と、終了の次のフレーム) を集めて、それぞれ一番近い拍へ寄せる
		std::map<int, int> mapping;
		for (const Item& item : items) { mapping[item.start] = item.start; mapping[item.end + 1] = item.end + 1; }
		boundaries = (int)mapping.size();
		int previous = -1, previous_original = -1;
		const int comfortable = (std::max)(2, (int)std::lround(0.2 * scene.fps));
		for (auto& [frame, target] : mapping) {
			int wanted = frame;
			if (frame > 0) {
				double time = frame / scene.fps;
				double snapped = first_beat + std::round((time - first_beat) / step) * step;
				int candidate = (int)std::llround(snapped * scene.fps);
				if (candidate >= 0 && std::abs(candidate - frame) / scene.fps <= max_shift + 1e-9) wanted = candidate;
				else kept_far++;
			}
			// 前の境目に近付きすぎない (同じ拍に2つの境目が寄ると、場面が一瞬で終わってしまう)
			int minimum = previous < 0 ? 0 : (std::min)(frame - previous_original, comfortable);
			if (previous >= 0 && wanted < previous + minimum) {
				wanted = (std::max)(frame, previous + minimum);
				collisions++;
			}
			previous_original = frame;
			if (wanted != frame) {
				moved_boundaries++;
				largest = (std::max)(largest, std::abs(wanted - frame) / scene.fps);
			}
			target = wanted;
			previous = wanted;
		}
		for (Item& item : items) {
			item.new_start = mapping[item.start];
			item.new_end = mapping[item.end + 1] - 1;
			if (item.new_start != item.start || item.new_end != item.end) changed++;
		}
		if (dry_run || changed == 0) return;
		// 動かす分を一度取り除いてから置き直す (順に動かすと、隣とぶつかって動かせないことがある)
		std::vector<Item*> moving;
		for (Item& item : items) {
			if (item.new_start == item.start && item.new_end == item.end) continue;
			LPCSTR alias = edit->get_object_alias(item.object);
			if (!alias) { failed++; continue; }
			item.alias = alias;
			if (LPCWSTR name = edit->get_object_name(item.object)) item.name = name;
			moving.push_back(&item);
		}
		for (Item* item : moving) edit->delete_object(item->object);
		for (Item* item : moving) {
			// エイリアスに書かれた長さが優先されるので、新しい長さに書き換えてから置く
			std::string alias = item->alias;
			size_t line = alias.find("frame=");
			if (line != std::string::npos) {
				size_t stop = alias.find_first_of("\r\n", line);
				alias.replace(line, (stop == std::string::npos ? alias.size() : stop) - line,
					"frame=" + std::to_string(item->new_start) + "," + std::to_string(item->new_end));
			}
			OBJECT_HANDLE created = edit->create_object_from_alias(alias.c_str(), item->layer, item->new_start, item->new_end - item->new_start + 1);
			if (created) {
				// それでも長さが違う時は、終了点を動かして合わせる
				OBJECT_LAYER_FRAME placed = edit->get_object_layer_frame(created);
				if (placed.end != item->new_end) edit->move_object_section(created, edit->get_object_section_num(created), item->new_end);
				placed = edit->get_object_layer_frame(created);
				if (placed.start != item->new_start || placed.end != item->new_end) failed++;
			}
			if (!created) {
				// 置けなかった時は元の位置に戻す
				created = edit->create_object_from_alias(item->alias.c_str(), item->layer, item->start, item->end - item->start + 1);
				failed++;
			}
			if (created && !item->name.empty()) edit->set_object_name(created, item->name.c_str());
		}
	};
	bool ok = dry_run ? read_section([&](EDIT_SECTION* edit) { run(edit); }) : edit_section([&](EDIT_SECTION* edit) { run(edit); });
	if (!ok) return error(dry_run ? kCannotRead : kCannotEdit);
	json result = { {"objects", (int)items.size()}, {"boundaries", boundaries}, {"boundaries_moved", moved_boundaries},
		{"objects_changed", changed - failed}, {"largest_shift", std::round(largest * 1000.0) / 1000.0} };
	if (kept_far) result["kept_too_far"] = kept_far;
	if (collisions) {
		result["kept_too_close"] = collisions;
		result["hint"] = "拍より短い間隔で切り替わる場面があり、同じ拍に寄ってしまう境目 (kept_too_close) は元の位置のままにしました。数が多い時は subdivision を 2 (半拍) にすると合わせられます。";
	}
	if (failed) result["failed"] = failed;
	if (items.empty()) result["note"] = "対象のオブジェクトがありません。layers で素材のあるレイヤーを指定してください。";
	else if (dry_run) result["note"] = "dry_run なので何も変えていません。";
	else if (kept_far) result["note"] = "max_shift より遠い境目 (kept_too_far) は動かしていません。もっと寄せたい時は max_shift を大きくするか、subdivision を 2 にしてください。";
	return result;
}

// エイリアスの長さを書き換えて、指定の位置に置く (エイリアスに書かれた長さが優先される為)
OBJECT_HANDLE create_from_alias_at(EDIT_SECTION* edit, std::string alias, int layer, int start, int end, const std::wstring& name) {
	size_t line = alias.find("frame=");
	if (line != std::string::npos) {
		size_t stop = alias.find_first_of("\r\n", line);
		alias.replace(line, (stop == std::string::npos ? alias.size() : stop) - line, "frame=" + std::to_string(start) + "," + std::to_string(end));
	}
	OBJECT_HANDLE created = edit->create_object_from_alias(alias.c_str(), layer, start, end - start + 1);
	if (!created) return nullptr;
	OBJECT_LAYER_FRAME placed = edit->get_object_layer_frame(created);
	if (placed.end != end) edit->move_object_section(created, edit->get_object_section_num(created), end);
	if (!name.empty()) edit->set_object_name(created, name.c_str());
	return created;
}

// 既にある場面を、新しい区切り (曲の構成) に合わせて組み直す。
// 場面は順番を保ったまま新しい枠に割り当て、余る場面は全体から均等に間引き、足りない所には空の枠を作る。
// 他のレイヤーの演出 (フラッシュ・フィルタオブジェクト・テロップなど) は、付いていた場面と一緒に動かす。
json tool_retime_scenes(const json& input) {
	std::vector<double> times;
	std::string message;
	if (!collect_cut_times(input, times, message)) return error(message);
	std::vector<int> layers;
	if (input.contains("layers") && input["layers"].is_array()) {
		for (const auto& value : input["layers"]) if (value.is_number_integer() && value.get<int>() >= 1) layers.push_back(value.get<int>() - 1);
	}
	if (layers.empty()) layers = { 0, 1 };
	const bool dry_run = input.value("dry_run", false), follow = input.value("move_other_layers", true);
	const std::string surplus = input.value("surplus", "thin");
	if (surplus != "thin" && surplus != "tail") return error("surplus は thin (全体から均等に間引く) か tail (後ろを削る) です。");

	struct Item { OBJECT_HANDLE object; int layer, start, end; std::string alias; std::wstring name; int new_start = -1, new_end = -1; bool empty_slot = false; };
	struct Slot { int start, end, source = -1; };
	std::vector<Item> scenes, others;
	std::vector<Slot> slots;
	int kept = 0, removed = 0, added = 0, others_moved = 0, others_removed = 0, failed = 0, empty_removed = 0;
	json removed_list = json::array();
	double new_length = 0;
	auto run = [&](EDIT_SECTION* edit) {
		Scene scene = get_scene();
		auto collect = [&](int layer, std::vector<Item>& into) {
			for_each_object(edit, layer, [&](OBJECT_HANDLE object, const OBJECT_LAYER_FRAME& position) {
				Item item{ object, layer, position.start, position.end };
				if (LPCSTR alias = edit->get_object_alias(object)) item.alias = alias;
				if (LPCWSTR name = edit->get_object_name(object)) item.name = name;
				into.push_back(std::move(item));
				return true;
			});
		};
		for (int layer : layers) collect(layer, scenes);
		std::stable_sort(scenes.begin(), scenes.end(), [](const Item& x, const Item& y) { return x.start < y.start; });
		for (size_t i = 0; i + 1 < times.size(); i++) {
			int start = (std::max)(0, scene.to_frame(times[i])), end = scene.to_frame(times[i + 1]) - 1;
			if (end >= start) slots.push_back({ start, end });
		}
		if (slots.empty()) return;
		// 素材の入っていない枠は、数合わせの時に先に手放す (素材の入った場面を優先して残す)
		for (Item& item : scenes) {
			LPCSTR kind = edit->get_object_item_value(item.object, L"図形", L"図形の種類");
			item.empty_slot = kind && std::string(kind) == "背景" && item.name.rfind(L"素材枠", 0) == 0;
		}
		std::vector<int> candidates;	// 新しい枠に割り当てる場面 (元の順番)
		for (int i = 0; i < (int)scenes.size(); i++) candidates.push_back(i);
		int excess = (int)candidates.size() - (int)slots.size();
		if (excess > 0) {
			std::vector<int> filled;
			for (int index : candidates) if (!scenes[index].empty_slot) filled.push_back(index);
			if ((int)filled.size() >= (int)slots.size()) { empty_removed = (int)candidates.size() - (int)filled.size(); candidates = filled; }
		}
		const int old_count = (int)candidates.size(), new_count = (int)slots.size();
		std::vector<int> slot_of(scenes.size(), -1);
		for (int j = 0; j < new_count && old_count > 0; j++) {
			int pick;
			if (old_count >= new_count) pick = surplus == "tail" ? j : (int)((long long)j * old_count / new_count);
			else {
				// 足りない時は、場面を全体に散らして、間に空の枠を挟む
				pick = (int)((long long)j * old_count / new_count);
				if (j > 0 && pick == (int)((long long)(j - 1) * old_count / new_count)) pick = -1;
			}
			if (pick < 0) continue;
			slots[j].source = candidates[pick];
			slot_of[candidates[pick]] = j;
		}
		for (size_t i = 0; i < scenes.size(); i++) {
			if (slot_of[i] < 0) {
				removed++;
				if (!scenes[i].empty_slot && removed_list.size() < 30) removed_list.push_back({ {"start", scene.to_sec(scenes[i].start)}, {"layer", scenes[i].layer + 1} });
				continue;
			}
			kept++;
			scenes[i].new_start = slots[slot_of[i]].start;
			scenes[i].new_end = slots[slot_of[i]].end;
		}
		for (const Slot& slot : slots) if (slot.source < 0) added++;
		new_length = scene.to_sec(slots.back().end + 1);

		// 他のレイヤーのオブジェクトは、付いていた場面と同じように動かす (音声は動かさない)
		const int old_end = scenes.empty() ? 0 : scenes.back().end + 1, new_end = slots.back().end + 1;
		auto map_frame = [&](int frame, bool& dropped) {
			dropped = false;
			if (scenes.empty()) return frame;
			if (frame >= old_end) return new_end + (frame - old_end);
			// frame を含む場面 (場面の間の隙間は、前の場面に含める)
			int index = 0;
			for (int i = 0; i < (int)scenes.size(); i++) if (scenes[i].start <= frame) index = i;
			if (frame < scenes[0].start) return (std::min)(frame, slots[0].start);
			if (slot_of[index] >= 0) {
				const Item& item = scenes[index];
				int next_start = index + 1 < (int)scenes.size() ? scenes[index + 1].start : old_end;
				double ratio = (double)(frame - item.start) / (std::max)(1, next_start - item.start);
				return item.new_start + (int)std::lround(ratio * (item.new_end + 1 - item.new_start));
			}
			// 消える場面の中 : 次に残る場面の頭へ寄せる
			dropped = true;
			for (int i = index + 1; i < (int)scenes.size(); i++) if (slot_of[i] >= 0) return scenes[i].new_start;
			return new_end;
		};
		if (follow) {
			std::set<int> scene_layers(layers.begin(), layers.end());
			EDIT_INFO info{};
			g_edit->get_edit_info(&info, sizeof(info));
			for (int layer = 0; layer <= info.layer_max; layer++) {
				if (scene_layers.count(layer)) continue;
				std::vector<Item> row;
				collect(layer, row);
				int previous_end = -1;
				for (Item& item : row) {
					std::vector<AliasSection> sections = parse_alias_sections(item.alias);
					if (!sections.empty() && sections[0].name == "音声ファイル") { previous_end = item.end; continue; }
					bool dropped_start = false, dropped_end = false;
					int start = map_frame(item.start, dropped_start), end = map_frame(item.end + 1, dropped_end) - 1;
					const int length = item.end - item.start + 1;
					// フラッシュのような短い演出は、長さを変えずに位置だけ動かす
					if (length <= (int)std::lround(0.6 * scene.fps)) end = start + length - 1;
					if (start <= previous_end) start = previous_end + 1;
					bool gone = (dropped_start && (dropped_end || length <= (int)std::lround(0.6 * scene.fps))) || end < start;
					if (gone) { item.new_start = -1; others_removed++; }
					else {
						item.new_start = start; item.new_end = end; previous_end = end;
						if (start != item.start || end != item.end) others_moved++;
					}
					others.push_back(std::move(item));
				}
			}
		}
		if (dry_run) return;

		// 一度全部取り除いてから置き直す (順に動かすと、隣とぶつかって動かせない)
		for (Item& item : scenes) edit->delete_object(item.object);
		for (Item& item : others) if (item.new_start != item.start || item.new_end != item.end) edit->delete_object(item.object);
		for (Item& item : scenes) {
			if (item.new_start < 0) continue;
			if (!create_from_alias_at(edit, item.alias, item.layer, item.new_start, item.new_end, item.name)) {
				// 元のレイヤーに置けない時は、場面用のもう一方のレイヤーへ
				bool placed = false;
				for (int layer : layers) if (!placed && layer != item.layer && create_from_alias_at(edit, item.alias, layer, item.new_start, item.new_end, item.name)) placed = true;
				if (!placed) failed++;
			}
		}
		int number = 1;
		for (size_t j = 0; j < slots.size(); j++) {
			if (slots[j].source >= 0) continue;
			int layer = layers[j % layers.size()];
			if (is_occupied(edit, layer, slots[j].start, slots[j].end)) layer = layers[(j + 1) % layers.size()];
			OBJECT_HANDLE object = is_occupied(edit, layer, slots[j].start, slots[j].end) ? nullptr : edit->create_object(L"図形", layer, slots[j].start, slots[j].end - slots[j].start + 1);
			if (!object) { failed++; continue; }
			edit->set_object_item_value(object, L"図形", L"図形の種類", "背景");
			edit->set_object_item_value(object, L"図形", L"色", (j % 2 == 0) ? "2b2f3a" : "3d4354");
			edit->set_object_name(object, (L"素材枠: 追加" + std::to_wstring(number++)).c_str());
		}
		for (Item& item : others) {
			if (item.new_start < 0 || (item.new_start == item.start && item.new_end == item.end)) continue;
			if (!create_from_alias_at(edit, item.alias, item.layer, item.new_start, item.new_end, item.name)) failed++;
		}
	};
	bool ok = dry_run ? read_section([&](EDIT_SECTION* edit) { run(edit); }) : edit_section([&](EDIT_SECTION* edit) { run(edit); });
	if (!ok) return error(dry_run ? kCannotRead : kCannotEdit);
	if (slots.empty()) return error("区切りから場面を作れませんでした (区切りの間隔が1フレームより短い)。");
	json result = { {"scenes_before", (int)scenes.size()}, {"scenes_after", (int)slots.size()}, {"kept", kept}, {"removed", removed}, {"added_empty_slots", added},
		{"other_objects_moved", others_moved}, {"other_objects_removed", others_removed}, {"length", new_length} };
	if (empty_removed) result["removed_empty_slots"] = empty_removed;
	if (!removed_list.empty()) result["removed_scenes"] = removed_list;
	if (failed) result["failed"] = failed;
	std::string note = dry_run ? "dry_run なので何も変えていません。" : "";
	if (added) note += std::string(note.empty() ? "" : " ") + "足りない所には空の枠 (素材枠) を作りました。fill_empty_slots か place_materials で素材を入れてください。";
	if (failed) note += std::string(note.empty() ? "" : " ") + "置き直せなかったオブジェクトがあります (failed)。「元に戻す」で戻せます。";
	if (!note.empty()) result["note"] = note;
	return result;
}

// BPMのグリッドとマークをタイムラインに書き込む (ユーザーが目で見て直せるようにする)
json tool_set_tempo_marks(const json& input) {
	bool has_bpm = input.contains("bpm") && input["bpm"].is_number() && input["bpm"].get<double>() > 0;
	bool has_marks = input.contains("marks") && input["marks"].is_array() && !input["marks"].empty();
	bool clear = input.value("clear_marks", false);
	if (!has_bpm && !has_marks && !clear) return error("bpm (テンポ) か marks ([{time, memo}]) を指定してください。");
	int marked = 0, cleared = 0;
	bool grid_set = false, unsupported = false;
	bool ok = edit_section([&](EDIT_SECTION* edit) {
		Scene scene = get_scene();
		if (has_bpm) {
			if (!edit->set_grid_bpm) unsupported = true;
			else {
				int beat = (std::clamp)(input.contains("beat") && input["beat"].is_number_integer() ? input["beat"].get<int>() : 4, 1, 32);
				double offset = input.contains("offset") && input["offset"].is_number() ? input["offset"].get<double>() : 0.0;
				edit->set_grid_bpm((float)input["bpm"].get<double>(), beat, (float)offset);
				grid_set = true;
			}
		}
		if ((has_marks || clear) && (!edit->set_mark_frame || !edit->get_mark_frame_list || !edit->clear_mark_frame)) {
			unsupported = true;
			return;
		}
		if (clear) {
			// このツールが付けたマーク (メモが ♪ で始まるもの) だけを消す。ユーザーが付けたマークは残す
			int count = edit->get_mark_frame_list(nullptr, 0);
			std::vector<int> frames((std::max)(count, 0));
			if (count > 0) count = edit->get_mark_frame_list(frames.data(), count);
			for (int i = 0; i < count; i++) {
				LPCWSTR memo = edit->get_mark_frame_memo ? edit->get_mark_frame_memo(frames[i]) : nullptr;
				if (memo && memo[0] == L'♪') { edit->clear_mark_frame(frames[i]); cleared++; }
			}
		}
		if (has_marks) {
			for (const auto& mark : input["marks"]) {
				if (!mark.is_object() || !mark.contains("time") || !mark["time"].is_number() || marked >= 200) continue;
				std::wstring memo = L"♪ " + to_wide(mark.value("memo", ""));
				edit->set_mark_frame((std::max)(0, scene.to_frame(mark["time"].get<double>())), memo.c_str());
				marked++;
			}
		}
	});
	if (!ok) return error(kCannotEdit);
	json result = json::object();
	if (grid_set) result["grid_bpm"] = input["bpm"];
	if (has_marks) result["marked"] = marked;
	if (clear) result["cleared"] = cleared;
	if (unsupported) result["note"] = "このバージョンのAviUtl2では、グリッドかマークの設定に対応していません。";
	else result["note"] = "グリッドとマークの変更は「元に戻す」の対象外です。";
	return result;
}

const ToolEntry kTools[] = {
	{"get_project_info", tool_get_project_info, false},
	{"get_effect_items", tool_get_effect_items, false},
	{"get_timeline", tool_get_timeline, false},
	{"get_object_detail", tool_get_object_detail, false},
	{"get_media_info", tool_get_media_info, false},
	{"list_directory", tool_list_directory, false},
	{"list_resources", tool_list_resources, false},
	{"edit_timeline", tool_edit_timeline, true},
	{"create_cut_slots", tool_create_cut_slots, true},
	{"place_materials", tool_place_materials, true},
	{"fill_empty_slots", tool_fill_empty_slots, true},
	{"apply_to_objects", tool_apply_to_objects, true},
	{"snap_cuts_to_beats", tool_snap_cuts_to_beats, true},
	{"set_tempo_marks", tool_set_tempo_marks, true},
	{"retime_scenes", tool_retime_scenes, true},
	{"output_video", tool_output_video, true},
};

} // namespace

//----------------------------------------------------------------------------
// 公開関数
//----------------------------------------------------------------------------
void set_data_folder(const std::wstring& folder) {
	g_data_folder = folder;
	if (!g_data_folder.empty() && g_data_folder.back() != L'\\' && g_data_folder.back() != L'/') g_data_folder += L'\\';
	g_script_loaded = false;
	g_script_items.clear();
	g_script_information.clear();
}

void set_edit_handle(EDIT_HANDLE* handle) {
	g_edit = handle;
}

bool request_scene_render(double seconds, void* param, void (*callback)(void*, int, const void*, int, int, int)) {
	if (!g_edit) return false;
	Scene scene = get_scene();
	int frame = (std::max)(0, scene.to_frame(seconds));
	return g_edit->rendering_scene_video(frame, param, callback);
}

bool is_editing_tool(const std::string& name) {
	for (const auto& tool : kTools) {
		if (name == tool.name) return tool.editing;
	}
	return false;
}

json run(const std::string& name, const json& input) {
	if (!g_edit) return error("編集ハンドルが初期化されていません。");
	for (const auto& tool : kTools) {
		if (name != tool.name) continue;
		try {
			return tool.func(input.is_object() ? input : json::object());
		} catch (const std::exception& e) {
			return error(std::string("ツールの入力が不正です: ") + e.what());
		}
	}
	return error("不明なツールです: " + name);
}

std::string describe_current_state() {
	if (!g_edit) return {};
	Scene scene = get_scene();
	json state = { {"project", project_info_json(scene)} };
	json selected = json::array();
	read_section([&](EDIT_SECTION* edit) {
		int count = min(edit->get_selected_object_num(), 50);
		for (int i = 0; i < count; i++) {
			if (OBJECT_HANDLE object = edit->get_selected_object(i)) selected.push_back(describe_object(edit, scene, object));
		}
		if (selected.empty()) {
			if (OBJECT_HANDLE object = edit->get_focus_object()) selected.push_back(describe_object(edit, scene, object));
		}
	});
	state["selected_objects"] = selected;
	return state.dump();
}

std::string describe_environment() {
	if (!g_edit) return {};
	Scene scene = get_scene();

	// エフェクトを種別毎にまとめる
	struct EffectList {
		std::map<std::string, std::vector<std::string>> groups;
	} effects;
	g_edit->enum_effect_name(&effects, [](void* param, LPCWSTR name, int type, int flag) {
		auto& list = *static_cast<EffectList*>(param);
		std::string group = effect_type_name(type);
		if (type == EDIT_HANDLE::EFFECT_TYPE_FILTER) {
			// フィルタ効果は映像用・音声用を分ける
			bool video = (flag & EDIT_HANDLE::EFFECT_FLAG_VIDEO) != 0;
			bool audio = (flag & EDIT_HANDLE::EFFECT_FLAG_AUDIO) != 0;
			group = audio && !video ? "filter_audio" : "filter_video";
		} else if (type == EDIT_HANDLE::EFFECT_TYPE_INPUT) {
			group = (flag & EDIT_HANDLE::EFFECT_FLAG_AUDIO) && !(flag & EDIT_HANDLE::EFFECT_FLAG_VIDEO) ? "input_audio" : "input_video";
		}
		list.groups[group].push_back(to_utf8(name));
	});

	// 導入されているプラグイン・スクリプト
	json modules = json::array();
	g_edit->enum_module_info(&modules, [](void* param, MODULE_INFO* info) {
		auto& list = *static_cast<json*>(param);
		json module = { {"type", module_type_name(info->type)}, {"name", to_utf8(info->name)} };
		std::string information = to_utf8(info->information);
		if (!information.empty() && information != module["name"].get<std::string>()) module["info"] = information;
		list.push_back(std::move(module));
	});

	json environment = {
		{"project", project_info_json(scene)},
		{"effects", effects.groups},
		{"installed_modules", modules},
	};
	return environment.dump(1, '\t');
}


json tool_definitions() {
	return json::parse(kToolsJson);
}

}
