// 単体検証用ハーネス
//
// AviUtl2本体を起動せずに、ツール処理 (host_tools) とAIとの往復 (Agent) を確認する。
// 本体の編集APIは、メモリ上の簡易タイムラインで動く偽物に差し替えている。
// 偽物は本体の細かい挙動までは再現しないので、実機での確認の代わりにはならない。
//
// usage: aidirector_tests <模擬APIサーバーのURL> <依頼文> [aws]
//        (awsを付けると Claude Platform on AWS 方式の認証ヘッダーで送る)
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincrypt.h>
#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <aviutl2_sdk/plugin2.h>

#include "../src/host_tools.h"
#include "../src/llm.h"
#include "../src/media.h"
#include "../src/catalog.h"
#include "../src/audio.h"
#include <fstream>
#include "../src/prompt.h"
#include "../src/util.h"

namespace {

struct FakeEffect {
	std::wstring name;
	std::map<std::wstring, std::string> items;
};

struct FakeObject {
	int layer, start, end;
	std::wstring name;
	std::vector<int> keyframes;
	std::vector<std::unique_ptr<FakeEffect>> effects;
};

std::vector<std::unique_ptr<FakeObject>> g_objects;
EDIT_INFO g_info{};
std::string g_string;	// 文字列返却用
std::wstring g_wide;

// 偽の環境で使えるエフェクトと設定項目
struct EffectSpec {
	const wchar_t* name;
	int type, flag;
	std::vector<std::pair<const wchar_t*, int>> items;
};
const std::vector<EffectSpec> kEffects = {
	{L"テキスト", EDIT_HANDLE::EFFECT_TYPE_INPUT, 1, {{L"サイズ", 2}, {L"文字色", 7}, {L"フォント", 13}, {L"テキスト", 4}}},
	{L"図形", EDIT_HANDLE::EFFECT_TYPE_INPUT, 1, {{L"図形の種類", 14}, {L"サイズ", 2}, {L"色", 7}}},
	{L"標準描画", EDIT_HANDLE::EFFECT_TYPE_OUTPUT, 1, {{L"X", 2}, {L"Y", 2}, {L"拡大率", 2}, {L"透明度", 2}}},
	{L"フェード", EDIT_HANDLE::EFFECT_TYPE_FILTER, 1, {{L"イン", 2}, {L"アウト", 2}}},
	{L"縁取り", EDIT_HANDLE::EFFECT_TYPE_FILTER, 1, {{L"サイズ", 2}, {L"縁色", 7}}},
	{L"音量", EDIT_HANDLE::EFFECT_TYPE_FILTER, 2, {{L"音量", 2}}},
};

const EffectSpec* find_spec(LPCWSTR name) {
	for (const auto& spec : kEffects) {
		if (wcscmp(spec.name, name) == 0) return &spec;
	}
	return nullptr;
}

FakeObject* as_object(OBJECT_HANDLE handle) { return (FakeObject*)handle; }

bool overlaps(const FakeObject* self, int layer, int start, int end) {
	for (const auto& object : g_objects) {
		if (object.get() != self && object->layer == layer && object->start <= end && object->end >= start) return true;
	}
	return false;
}

FakeEffect* find_effect_in(FakeObject* object, LPCWSTR name) {
	for (auto& effect : object->effects) {
		if (effect->name == name) return effect.get();
	}
	return nullptr;
}

EDIT_SECTION make_section() {
	EDIT_SECTION section{};
	section.info = &g_info;
	section.find_object = [](int layer, int frame) -> OBJECT_HANDLE {
		FakeObject* best = nullptr;
		for (auto& object : g_objects) {
			if (object->layer != layer || object->end < frame) continue;
			if (!best || object->start < best->start) best = object.get();
		}
		return best;
	};
	section.get_object_layer_frame = [](OBJECT_HANDLE handle) {
		auto object = as_object(handle);
		return OBJECT_LAYER_FRAME{ object->layer, object->start, object->end };
	};
	section.get_effect_list = [](OBJECT_HANDLE handle, EFFECT_HANDLE* list, int count) {
		auto object = as_object(handle);
		if (!list) return (int)object->effects.size();
		int written = 0;
		for (auto& effect : object->effects) {
			if (written >= count) break;
			list[written++] = effect.get();
		}
		return written;
	};
	section.get_effect_name = [](EFFECT_HANDLE effect) -> LPCWSTR { return ((FakeEffect*)effect)->name.c_str(); };
	section.get_object_name = [](OBJECT_HANDLE handle) -> LPCWSTR {
		auto object = as_object(handle);
		return object->name.empty() ? nullptr : object->name.c_str();
	};
	section.get_object_item_value = [](OBJECT_HANDLE handle, LPCWSTR effect_name, LPCWSTR item) -> LPCSTR {
		auto effect = find_effect_in(as_object(handle), effect_name);
		if (!effect) return nullptr;
		auto found = effect->items.find(item);
		if (found == effect->items.end()) return nullptr;
		g_string = found->second;
		return g_string.c_str();
	};
	section.set_object_item_value = [](OBJECT_HANDLE handle, LPCWSTR effect_name, LPCWSTR item, LPCSTR value) {
		auto effect = find_effect_in(as_object(handle), effect_name);
		auto spec = find_spec(effect_name);
		if (!effect || !spec) return false;
		for (const auto& entry : spec->items) {
			if (wcscmp(entry.first, item) == 0) {
				effect->items[item] = value;
				return true;
			}
		}
		return false;
	};
	section.get_object_alias = [](OBJECT_HANDLE handle) -> LPCSTR {
		auto object = as_object(handle);
		g_string = "[Object]\nframe=" + std::to_string(object->start) + "," + std::to_string(object->end) + "\n";
		int index = 0;
		for (auto& effect : object->effects) {
			g_string += "[Object." + std::to_string(index++) + "]\neffect.name=" + to_utf8(effect->name) + "\n";
			for (auto& item : effect->items) g_string += to_utf8(item.first) + "=" + item.second + "\n";
		}
		return g_string.c_str();
	};
	section.create_object = [](LPCWSTR effect_name, int layer, int frame, int length) -> OBJECT_HANDLE {
		auto spec = find_spec(effect_name);
		if (!spec || spec->type != EDIT_HANDLE::EFFECT_TYPE_INPUT || length <= 0) return nullptr;
		if (overlaps(nullptr, layer, frame, frame + length - 1)) return nullptr;
		auto object = std::make_unique<FakeObject>();
		object->layer = layer;
		object->start = frame;
		object->end = frame + length - 1;
		object->effects.push_back(std::make_unique<FakeEffect>(FakeEffect{ effect_name }));
		object->effects.push_back(std::make_unique<FakeEffect>(FakeEffect{ L"標準描画" }));
		g_objects.push_back(std::move(object));
		g_info.frame_max = max(g_info.frame_max, frame + length - 1);
		g_info.layer_max = max(g_info.layer_max, layer);
		return g_objects.back().get();
	};
	section.create_object_from_alias = [](LPCSTR, int, int, int) -> OBJECT_HANDLE { return nullptr; };
	section.create_object_from_media_file = [](LPCWSTR, int, int, int) -> OBJECT_HANDLE { return nullptr; };
	section.set_object_name = [](OBJECT_HANDLE handle, LPCWSTR name) { as_object(handle)->name = name ? name : L""; };
	section.create_effect = [](OBJECT_HANDLE handle, LPCWSTR effect_name) -> EFFECT_HANDLE {
		auto spec = find_spec(effect_name);
		if (!spec || spec->type != EDIT_HANDLE::EFFECT_TYPE_FILTER) return nullptr;
		auto object = as_object(handle);
		object->effects.insert(object->effects.end() - 1, std::make_unique<FakeEffect>(FakeEffect{ effect_name }));
		return (object->effects.end() - 2)->get();
	};
	section.set_effect_item_value = [](EFFECT_HANDLE handle, LPCWSTR item, LPCSTR value) {
		auto effect = (FakeEffect*)handle;
		auto spec = find_spec(effect->name.c_str());
		for (const auto& entry : spec->items) {
			if (wcscmp(entry.first, item) == 0) {
				effect->items[item] = value;
				return true;
			}
		}
		return false;
	};
	section.find_effect = [](OBJECT_HANDLE handle, LPCWSTR name) -> EFFECT_HANDLE { return find_effect_in(as_object(handle), name); };
	section.delete_effect = [](OBJECT_HANDLE handle, EFFECT_HANDLE effect) {
		auto object = as_object(handle);
		for (auto it = object->effects.begin(); it != object->effects.end(); ++it) {
			if (it->get() == effect) {
				object->effects.erase(it);
				return true;
			}
		}
		return false;
	};
	section.move_object = [](OBJECT_HANDLE handle, int layer, int frame) {
		auto object = as_object(handle);
		int length = object->end - object->start;
		if (overlaps(object, layer, frame, frame + length)) return false;
		object->layer = layer;
		object->start = frame;
		object->end = frame + length;
		return true;
	};
	section.get_object_section_num = [](OBJECT_HANDLE handle) { return (int)as_object(handle)->keyframes.size() + 1; };
	section.move_object_section = [](OBJECT_HANDLE handle, int section_index, int frame) {
		auto object = as_object(handle);
		if (section_index != (int)object->keyframes.size() + 1 || frame < object->start) return false;
		if (overlaps(object, object->layer, object->start, frame)) return false;
		object->end = frame;
		return true;
	};
	section.delete_object = [](OBJECT_HANDLE handle) {
		for (auto it = g_objects.begin(); it != g_objects.end(); ++it) {
			if (it->get() == handle) {
				g_objects.erase(it);
				return;
			}
		}
	};
	section.create_object_section = [](OBJECT_HANDLE handle, int frame) {
		auto object = as_object(handle);
		if (frame <= object->start || frame >= object->end) return false;
		object->keyframes.push_back(frame);
		return true;
	};
	section.set_layer_name = [](int, LPCWSTR) {};
	section.set_cursor_layer_frame = [](int layer, int frame) {
		g_info.layer = layer;
		g_info.frame = frame;
	};
	section.set_scene_size = [](int width, int height) {
		g_info.width = width;
		g_info.height = height;
	};
	section.set_scene_frame_rate = [](int rate, int scale) {
		g_info.rate = rate;
		g_info.scale = scale;
	};
	section.get_selected_object_num = []() { return 0; };
	section.get_selected_object = [](int) -> OBJECT_HANDLE { return nullptr; };
	section.get_focus_object = []() -> OBJECT_HANDLE { return nullptr; };
	section.get_media_info = [](LPCWSTR, MEDIA_INFO*, int) { return false; };
	return section;
}

EDIT_HANDLE make_edit_handle() {
	EDIT_HANDLE handle{};
	handle.get_edit_info = [](EDIT_INFO* info, int size) { memcpy(info, &g_info, min((size_t)size, sizeof(g_info))); };
	handle.call_read_section_param = [](void* param, void (*func)(void*, EDIT_SECTION*)) {
		EDIT_SECTION section = make_section();
		func(param, &section);
		return true;
	};
	handle.call_edit_section_param = handle.call_read_section_param;
	handle.enum_effect_name = [](void* param, void (*func)(void*, LPCWSTR, int, int)) {
		for (const auto& spec : kEffects) func(param, spec.name, spec.type, spec.flag);
	};
	handle.enum_effect_item = [](LPCWSTR effect, void* param, void (*func)(void*, LPCWSTR, int)) {
		auto spec = find_spec(effect);
		if (!spec) return false;
		for (const auto& item : spec->items) func(param, item.first, item.second);
		return true;
	};
	handle.enum_module_info = [](void* param, void (*func)(void*, MODULE_INFO*)) {
		MODULE_INFO info{ MODULE_INFO::TYPE_PLUGIN_OUTPUT, L"MP4 Exporter", L"MP4 Exporter v1" };
		func(param, &info);
	};
	handle.enum_font_name = [](void* param, void (*func)(void*, LPCWSTR)) { func(param, L"Yu Gothic UI"); };
	handle.enum_figure_name = [](void* param, void (*func)(void*, LPCWSTR)) {
		func(param, L"円");
		func(param, L"四角形");
	};
	handle.enum_transition_name = [](void* param, void (*func)(void*, LPCWSTR)) { func(param, L"クロスフェード"); };
	handle.enum_scene_name = [](void* param, void (*func)(void*, LPCWSTR, int)) { func(param, L"Root", 0); };
	handle.get_edit_state = []() { return (int)EDIT_HANDLE::EDIT_STATE_EDIT; };
	handle.output_file = [](LPCWSTR, LPCWSTR, void*, void (*)(void*, PROJECT_FILE*)) { return true; };
	return handle;
}

void print(const std::string& text) {
	fwrite(text.data(), 1, text.size(), stdout);
	fputc('\n', stdout);
	fflush(stdout);
}

int g_failed = 0;
void expect(bool condition, const char* what) {
	print(std::string(condition ? "  ok   " : "  FAIL ") + what);
	if (!condition) g_failed++;
}

// AIを介さずにツール単体を確認する
void test_tools() {
	print("[ツール単体]");
	json created = host_tools::run("edit_timeline", json::parse(R"({"operations":[
		{"op":"create_object","ref":"a","effect":"テキスト","start":1,"duration":2,"layer":3,"name":"題","values":[
			{"effect":"テキスト","item":"テキスト","value":"こんにちは"},
			{"effect":"標準描画","item":"X","value":-120.5},
			{"effect":"標準描画","item":"無い項目","value":"1"}]},
		{"op":"add_effect","target":{"ref":"a"},"effect":"フェード","values":[{"item":"イン","value":"0.5"}]},
		{"op":"create_object","effect":"図形","start":0,"duration":5},
		{"op":"create_object","effect":"図形","start":2,"duration":1},
		{"op":"create_object","effect":"テキスト","start":1.5,"duration":1,"layer":3},
		{"op":"create_object","effect":"フェード","start":0,"duration":1},
		{"op":"delete_object","target":{"ref":"a"}},
		{"op":"nazo"}
	]})"));
	const json& results = created["results"];
	expect(results[0].value("ok", false) && results[0]["layer"] == 3 && results[0]["start"] == 1.0 && results[0]["end"] == 3.0, "作成したオブジェクトの位置が秒・1始まりのレイヤーで返る");
	expect(results[0]["value_errors"].size() == 1, "存在しない項目だけがvalue_errorsに入る");
	expect(results[1]["effects"] == json::array({"テキスト", "フェード", "標準描画"}), "フィルタ効果が出力の前に追加される");
	expect(results[2]["layer"] == 1 && results[3]["layer"] == 2, "レイヤー省略時は重ならない一番小さいレイヤーに置く");
	expect(results[4].contains("error"), "重なる位置への作成はエラーになる");
	expect(results[5].contains("error"), "フィルタ効果はオブジェクトとして作成出来ずエラーになる");
	expect(results[6].contains("error"), "同じ呼び出しで作成したオブジェクトの削除は拒否する");
	expect(results[7].contains("error") && created.contains("note"), "不明なopはエラーになり全体のnoteが付く");

	json detail = host_tools::run("get_object_detail", json::parse(R"({"layer":3,"time":2})"));
	std::string alias = detail.value("alias", "");
	expect(alias.find("テキスト=こんにちは") != std::string::npos && alias.find("X=-120.50") != std::string::npos, "設定した値がエイリアスで読める (数値は小数2桁の文字列)");
	expect(host_tools::run("get_object_detail", json::parse(R"({"layer":3,"time":0.5})")).contains("error"), "オブジェクトの無い時間はエラーになる");

	json timeline = host_tools::run("get_timeline", json::object());
	expect(timeline["objects"].size() == 3 && timeline["objects"][2].value("text", "") == "こんにちは", "タイムライン一覧にテキスト内容が含まれる");

	json later = host_tools::run("edit_timeline", json::parse(R"({"operations":[
		{"op":"move_object","target":{"layer":3,"time":1.5},"start":10},
		{"op":"set_length","target":{"layer":3,"time":10.5},"duration":4},
		{"op":"add_keyframe","target":{"layer":3,"time":11},"time":12},
		{"op":"delete_object","target":{"layer":2,"time":2.5}},
		{"op":"set_values","target":{"layer":9,"time":0},"values":[]}
	]})"));
	expect(later["results"][0]["object"]["start"] == 10.0, "既存オブジェクトをlayer/timeで指定して移動出来る");
	expect(later["results"][1]["object"]["end"] == 14.0, "長さを変更出来る");
	expect(later["results"][2].value("sections", 0) == 2, "中間点を追加出来る");
	expect(later["results"][3].value("ok", false) && host_tools::run("get_timeline", json::object())["objects"].size() == 2, "既存オブジェクトを削除出来る");
	expect(later["results"][4].contains("error"), "存在しない対象はエラーになる");

	// 素材への差し替え: 偽の本体は素材を読めないので、「読めない時は元のオブジェクトを消さない」ことを確かめる
	wchar_t self[MAX_PATH];
	GetModuleFileNameW(nullptr, self, MAX_PATH);
	size_t before = host_tools::run("get_timeline", json::object())["objects"].size();
	json replaced = host_tools::run("edit_timeline", { {"operations", json::array({
		{ {"op", "replace_with_media"}, {"target", { {"layer", 3}, {"time", 10.5} }}, {"media_file", to_utf8(self)} },
		{ {"op", "replace_with_media"}, {"target", { {"layer", 3}, {"time", 10.5} }}, {"media_file", "C:\\none\\missing.jpg"} },
	})} });
	expect(replaced["results"][0].contains("error") && replaced["results"][1].contains("error")
		&& host_tools::run("get_timeline", json::object())["objects"].size() == before, "読み込めない素材への差し替えでは元のオブジェクトを消さない");

	json items = host_tools::run("get_effect_items", json::parse(R"({"effects":["フェード","無い"]})"));
	expect(items["フェード"].size() == 2 && items["無い"].contains("error"), "設定項目の一覧を取得出来る");
	expect(host_tools::run("list_resources", json::parse(R"({"kind":"figures"})"))["names"].size() == 2, "図形名の一覧を取得出来る");
	expect(host_tools::run("unknown", json::object()).contains("error"), "不明なツールはエラーになる");
	expect(host_tools::tool_definitions().size() == 23, "ツール定義のJSONが正しく読める");
	g_objects.clear();
	g_info.frame_max = g_info.layer_max = 0;
}

std::wstring g_test_video;

// 検証用の動画を合成する。640x360・30fps・6秒で、2秒ごとに背景色が 赤→緑→青 と切り替わる。
// 左上に白い四角があり (上下の向きの確認用)、黄色い四角が左から右へ動く
bool make_test_video(const std::wstring& path) {
	const int width = 640, height = 360, fps = 30, frames = 180;
	IMFSinkWriter* writer = nullptr;
	if (FAILED(MFCreateSinkWriterFromURL(path.c_str(), nullptr, nullptr, &writer))) return false;
	bool ok = false;
	IMFMediaType* out = nullptr;
	IMFMediaType* in = nullptr;
	MFCreateMediaType(&out);
	out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
	out->SetUINT32(MF_MT_AVG_BITRATE, 1500000);
	out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	MFSetAttributeSize(out, MF_MT_FRAME_SIZE, width, height);
	MFSetAttributeRatio(out, MF_MT_FRAME_RATE, fps, 1);
	MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
	MFCreateMediaType(&in);
	in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
	in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	in->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)(width * 4));	// 上から下の並び
	MFSetAttributeSize(in, MF_MT_FRAME_SIZE, width, height);
	MFSetAttributeRatio(in, MF_MT_FRAME_RATE, fps, 1);
	MFSetAttributeRatio(in, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
	DWORD stream = 0;
	if (SUCCEEDED(writer->AddStream(out, &stream)) && SUCCEEDED(writer->SetInputMediaType(stream, in, nullptr)) && SUCCEEDED(writer->BeginWriting())) {
		ok = true;
		const LONGLONG duration = 10000000LL / fps;
		for (int index = 0; index < frames && ok; index++) {
			IMFMediaBuffer* buffer = nullptr;
			IMFSample* sample = nullptr;
			MFCreateMemoryBuffer(width * height * 4, &buffer);
			BYTE* data = nullptr;
			buffer->Lock(&data, nullptr, nullptr);
			int scene = index / 60;
			uint32_t background = scene == 0 ? 0xffc02020 : scene == 1 ? 0xff20a020 : 0xff2020c0;	// BGRX (0xAARRGGBB)
			uint32_t* pixels = (uint32_t*)data;
			int box = 40 + (index % 60) * 8;
			for (int y = 0; y < height; y++) {
				for (int x = 0; x < width; x++) {
					uint32_t color = background;
					if (x < 80 && y < 60) color = 0xffffffff;
					else if (x >= box && x < box + 60 && y >= 220 && y < 280) color = 0xffffff00;
					pixels[y * width + x] = color;
				}
			}
			buffer->Unlock();
			buffer->SetCurrentLength(width * height * 4);
			MFCreateSample(&sample);
			sample->AddBuffer(buffer);
			sample->SetSampleTime(index * duration);
			sample->SetSampleDuration(duration);
			ok = SUCCEEDED(writer->WriteSample(stream, sample));
			sample->Release();
			buffer->Release();
		}
		ok = SUCCEEDED(writer->Finalize()) && ok;
	}
	in->Release();
	out->Release();
	writer->Release();
	return ok;
}

// base64のJPEGをファイルに書き出す (目で確認する為)
void save_image(const std::wstring& path, const std::string& base64) {
	DWORD size = 0;
	if (!CryptStringToBinaryA(base64.c_str(), (DWORD)base64.size(), CRYPT_STRING_BASE64, nullptr, &size, nullptr, nullptr)) return;
	std::vector<BYTE> bytes(size);
	CryptStringToBinaryA(base64.c_str(), (DWORD)base64.size(), CRYPT_STRING_BASE64, bytes.data(), &size, nullptr, nullptr);
	FILE* file = _wfopen(path.c_str(), L"wb");
	if (!file) return;
	fwrite(bytes.data(), 1, size, file);
	fclose(file);
}

void test_media() {
	print("[参考動画の読み取り]");
	wchar_t temp[MAX_PATH];
	GetTempPathW(MAX_PATH, temp);
	std::wstring folder = std::wstring(temp) + L"aidirector_test";
	CreateDirectoryW(folder.c_str(), nullptr);
	g_test_video = folder + L"\\reference.mp4";
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	MFStartup(MF_VERSION);
	bool made = make_test_video(g_test_video);
	MFShutdown();
	expect(made, "検証用の動画を合成出来る");
	if (!made) return;

	std::atomic<bool> cancelled{ false };
	json overview = media::tool_view_reference_video({ {"file", to_utf8(g_test_video)}, {"count", 6}, {"detect_cuts", true} }, cancelled);
	json summary = overview;
	summary.erase("_images");
	print("  " + summary.dump());
	expect(!overview.contains("error") && std::abs(overview.value("duration", 0.0) - 6.0) < 0.2, "動画の長さが読める");
	expect(overview.value("width", 0) == 640 && overview.value("height", 0) == 360, "解像度が読める");
	expect(overview.contains("_images") && overview["_images"].size() == 6, "等間隔に6枚のフレームが取れる");
	bool cuts_ok = overview.contains("cuts") && overview["cuts"].size() == 2
		&& std::abs(overview["cuts"][0].get<double>() - 2.0) < 0.15 && std::abs(overview["cuts"][1].get<double>() - 4.0) < 0.15;
	expect(cuts_ok, "カット (2秒と4秒) を検出出来る");
	if (overview.contains("_images")) {
		int index = 0;
		for (const auto& image : overview["_images"]) save_image(folder + L"\\overview" + std::to_wstring(index++) + L".jpg", image.value("data", ""));
	}

	json detail = media::tool_view_reference_video({ {"file", to_utf8(g_test_video)}, {"times", {0.5, 2.5, 4.5}} }, cancelled);
	expect(detail.contains("_images") && detail["_images"].size() == 3, "指定した時間のフレームが取れる");
	if (detail.contains("_images")) {
		int index = 0;
		for (const auto& image : detail["_images"]) save_image(folder + L"\\detail" + std::to_wstring(index++) + L".jpg", image.value("data", ""));
	}
	expect(media::tool_view_reference_video({ {"file", "C:\\none\\missing.mp4"} }, cancelled).contains("error"), "存在しないファイルはエラーになる");
	// 素材の中身を見る (写真は上で書き出したJPEG、動画は合成した動画を使う)
	json materials = media::tool_view_media_files({ {"files", { to_utf8(folder + L"\\detail0.jpg"), to_utf8(g_test_video), to_utf8(folder + L"\\none.png") }}, {"frames_per_video", 3} }, cancelled);
	json listing = materials;
	listing.erase("_images");
	print("  " + listing.dump());
	expect(materials.contains("_images") && materials["_images"].size() == 4, "写真1枚と動画3フレームの画像が返る");
	expect(materials["files"][0].value("kind", "") == "photo" && materials["files"][0].value("width", 0) == 640, "写真の解像度が読める");
	expect(materials["files"][1].value("kind", "") == "video" && std::abs(materials["files"][1].value("duration", 0.0) - 6.0) < 0.2, "動画の素材の長さが読める");
	expect(materials["files"][2].contains("error"), "存在しない素材はそのファイルだけエラーになる");
	if (materials.contains("_images")) {
		int index = 0;
		for (const auto& image : materials["_images"]) save_image(folder + L"\\material" + std::to_wstring(index++) + L".jpg", image.value("data", ""));
	}
	// 撮影時の向き (EXIF) 付きの写真があれば、回転して表示されるかを画像で確認出来るようにする (.dev\\exif.ps1 で作成)
	if (GetFileAttributesW((folder + L"\\exif.jpg").c_str()) != INVALID_FILE_ATTRIBUTES) {
		json rotated = media::tool_view_media_files({ {"files", { to_utf8(folder + L"\\exif.jpg") }} }, cancelled);
		expect(rotated.contains("_images") && rotated["files"][0].contains("note"), "撮影時の向きが付いた写真は回転して表示する");
		if (rotated.contains("_images")) save_image(folder + L"\\exif_view.jpg", rotated["_images"][0].value("data", ""));
	}
	cancelled = true;
	expect(media::tool_view_reference_video({ {"file", to_utf8(g_test_video)}, {"detect_cuts", true} }, cancelled).contains("error"), "中止するとエラーで戻る");
	print("  画像の出力先: " + to_utf8(folder));
}


// BGM の解析と歌詞の読み込み (合成した音で確かめる)
void test_audio() {
	print("BGM の解析と歌詞");
	wchar_t temp[MAX_PATH];
	GetTempPathW(MAX_PATH, temp);
	std::wstring folder = std::wstring(temp) + L"aidirector_test";
	CreateDirectoryW(folder.c_str(), nullptr);
	// 128BPM のクリック (0.5秒から)。3拍目ごとに低音。前半は小さく、後半は大きい
	const int rate = 44100, seconds = 40;
	const double interval = 60.0 / 128.0, first = 0.5;
	std::vector<int16_t> samples((size_t)rate * seconds, 0);
	unsigned seed = 12345;
	for (int beat = 0; first + beat * interval < seconds - 0.2; beat++) {
		size_t at = (size_t)((first + beat * interval) * rate);
		double gain = first + beat * interval < 15.0 ? 0.08 : 0.7;
		for (int i = 0; i < rate / 25; i++) {
			seed = seed * 1103515245u + 12345u;
			double noise = ((seed >> 16) & 0x7fff) / 16384.0 - 1.0, decay = std::exp(-i / (rate * 0.008));
			double value = noise * decay * gain * 0.6;
			if (beat % 4 == 2) value += std::sin(2 * 3.14159265 * 70.0 * i / rate) * std::exp(-i / (rate * 0.03)) * gain;
			samples[at + i] = (int16_t)((std::max)(-1.0, (std::min)(1.0, value)) * 30000);
		}
	}
	std::wstring wav = folder + L"\\click.wav";
	{
		std::ofstream file(wav, std::ios::binary);
		uint32_t data_size = (uint32_t)samples.size() * 2, riff_size = 36 + data_size, format_size = 16, byte_rate = rate * 2, sample_rate = rate;
		uint16_t pcm = 1, channels = 1, block = 2, bits = 16;
		file.write("RIFF", 4); file.write((char*)&riff_size, 4); file.write("WAVEfmt ", 8); file.write((char*)&format_size, 4);
		file.write((char*)&pcm, 2); file.write((char*)&channels, 2); file.write((char*)&sample_rate, 4); file.write((char*)&byte_rate, 4);
		file.write((char*)&block, 2); file.write((char*)&bits, 2); file.write("data", 4); file.write((char*)&data_size, 4);
		file.write((char*)samples.data(), data_size);
	}
	std::atomic<bool> cancelled{ false };
	DeleteFileW((folder + L"\\click.lrc").c_str());
	expect(audio::tool_analyze_music({ {"file", to_utf8(wav)} }, cancelled).contains("lyrics_hint"), "歌詞ファイルが無い時は、無いことを返す");
	{ std::ofstream file(folder + L"\\click.lrc", std::ios::binary); file << "[00:01.00]test\n"; }
	json music = audio::tool_analyze_music({ {"file", to_utf8(wav)} }, cancelled);
	print("  " + music.dump());
	auto phase_error = [](double time, double expected, double period) {
		double difference = std::fmod(time - expected, period);
		if (difference < 0) difference += period;
		return (std::min)(difference, period - difference);
	};
	expect(music.contains("bpm") && std::abs(music["bpm"].get<double>() - 128.0) < 0.3, "テンポを求められる");
	expect(music.contains("first_beat") && phase_error(music["first_beat"].get<double>(), first, interval) < 0.03, "拍の位置が合う");
	expect(music.contains("bar_start") && phase_error(music["bar_start"].get<double>(), first + 2 * interval, interval * 4) < 0.04, "低音の拍を小節の頭にする");
	bool rises = false;
	if (music.contains("sections") && music["sections"].size() >= 2) {
		const json& sections = music["sections"];
		rises = sections[0]["energy"] != "high" && sections[sections.size() - 1]["energy"] == "high"
			&& std::abs(sections[sections.size() - 1]["start"].get<double>() - 15.0) < 2.0;
	}
	expect(rises, "音量の変わり目で区間が分かれる");
	expect(music.value("lyrics_file", "") == to_utf8(folder + L"\\click.lrc"), "BGM と同じ名前の歌詞ファイルを見つける");
	bool roles = rises;
	if (rises) {
		const json& sections = music["sections"];
		const json& last = sections[sections.size() - 1];
		roles = sections[0].value("role", "") == "intro" && last.value("role", "") == "climax"
			&& last.value("cut_every_beats", 0.0) < sections[0].value("cut_every_beats", 0.0) && last.contains("brightness_hz");
	}
	expect(roles, "区間に役割と、切り替えの細かさの目安が付く");
	expect(music.contains("mood") && music["mood"].value("tempo_feel", "") == "fast" && music["mood"].contains("intensity") && music["mood"].contains("dynamics"), "曲調 (速さ・激しさ・抑揚) を返す");

	// 和音の入った曲 : 長調と短調を聞き分ける
	auto write_chords = [&](const std::wstring& path, bool minor) {
		// ハ長調 C-F-G-C / イ短調 Am-Dm-E-Am (1小節ずつ、120BPM)。主和音を長く鳴らす
		static const double kMajorChords[4][3] = { {261.63, 329.63, 392.00}, {349.23, 440.00, 523.25}, {392.00, 493.88, 587.33}, {261.63, 329.63, 392.00} };
		static const double kMinorChords[4][3] = { {220.00, 261.63, 329.63}, {293.66, 349.23, 440.00}, {329.63, 415.30, 493.88}, {220.00, 261.63, 329.63} };
		const int rate = 44100, seconds = 24;
		std::vector<int16_t> samples((size_t)rate * seconds, 0);
		unsigned seed = 777;
		for (size_t i = 0; i < samples.size(); i++) {
			double time = (double)i / rate, value = 0;
			const double* chord = (minor ? kMinorChords : kMajorChords)[(int)(time / 2.0) % 4];
			for (int k = 0; k < 3; k++) value += 0.12 * std::sin(2 * 3.14159265358979 * chord[k] * time) + 0.04 * std::sin(2 * 3.14159265358979 * chord[k] * 2 * time);
			value += 0.15 * std::sin(2 * 3.14159265358979 * chord[0] / 2 * time);
			double in_beat = std::fmod(time, 0.5);
			seed = seed * 1103515245u + 12345u;
			if (in_beat < 0.03) value += (((seed >> 16) & 0x7fff) / 16384.0 - 1.0) * std::exp(-in_beat / 0.008) * 0.4;
			samples[i] = (int16_t)((std::max)(-1.0, (std::min)(1.0, value)) * 30000);
		}
		std::ofstream file(path, std::ios::binary);
		uint32_t data_size = (uint32_t)samples.size() * 2, riff_size = 36 + data_size, format_size = 16, byte_rate = rate * 2, sample_rate = rate;
		uint16_t pcm = 1, channels = 1, block = 2, bits = 16;
		file.write("RIFF", 4); file.write((char*)&riff_size, 4); file.write("WAVEfmt ", 8); file.write((char*)&format_size, 4);
		file.write((char*)&pcm, 2); file.write((char*)&channels, 2); file.write((char*)&sample_rate, 4); file.write((char*)&byte_rate, 4);
		file.write((char*)&block, 2); file.write((char*)&bits, 2); file.write("data", 4); file.write((char*)&data_size, 4);
		file.write((char*)samples.data(), data_size);
	};
	write_chords(folder + L"\\major.wav", false);
	write_chords(folder + L"\\minor.wav", true);
	json major = audio::tool_analyze_music({ {"file", to_utf8(folder + L"\\major.wav")} }, cancelled);
	json minor = audio::tool_analyze_music({ {"file", to_utf8(folder + L"\\minor.wav")} }, cancelled);
	print("  major: " + (major.contains("mood") ? major["mood"].dump() : major.dump()));
	print("  minor: " + (minor.contains("mood") ? minor["mood"].dump() : minor.dump()));
	expect(major.contains("mood") && major["mood"].value("key", "") == "C major", "長調の曲の調を求められる");
	expect(minor.contains("mood") && minor["mood"].value("key", "") == "A minor", "短調の曲の調を求められる");
	json shifted = audio::tool_analyze_music({ {"file", to_utf8(wav)}, {"start", 10.0}, {"timeline_start", 5.0} }, cancelled);
	expect(shifted.contains("first_beat") && phase_error(shifted["first_beat"].get<double>(), first - 5.0, interval) < 0.03, "途中から使う音声はタイムライン上の時間で返る");
	expect(audio::tool_analyze_music({ {"file", "C:\\none\\missing.mp3"} }, cancelled).contains("error"), "存在しない音声はエラーになる");

	{ std::ofstream file(folder + L"\\lyrics.srt", std::ios::binary); file << "\xEF\xBB\xBF" "1\r\n00:00:01,500 --> 00:00:04,000\r\n空を見上げて\r\n歩き出す\r\n\r\n2\r\n00:01:02,250 --> 00:01:05,000\r\n君の手を握る\r\n"; }
	json srt = audio::tool_read_lyrics({ {"file", to_utf8(folder + L"\\lyrics.srt")}, {"timeline_start", 2.0} });
	expect(srt.value("timed", false) && srt["lines"].size() == 2 && srt["lines"][0]["text"] == "空を見上げて 歩き出す" && srt["lines"][0]["start"] == 3.5
		&& srt["lines"][1]["start"] == 64.25 && srt["lines"][1]["end"] == 67.0, "SRTの時間と文を読める");
	{
		// LRC は Shift_JIS で書かれていることが多い
		std::wstring text = L"[ti:テスト]\r\n[00:12.50]海へ行こう\r\n[00:20.00][01:10.00]笑って\r\n[00:30.00]\r\n";
		int length = WideCharToMultiByte(932, 0, text.data(), (int)text.size(), nullptr, 0, nullptr, nullptr);
		std::string bytes(length, '\0');
		WideCharToMultiByte(932, 0, text.data(), (int)text.size(), bytes.data(), length, nullptr, nullptr);
		std::ofstream file(folder + L"\\lyrics.lrc", std::ios::binary);
		file << bytes;
	}
	json lrc = audio::tool_read_lyrics({ {"file", to_utf8(folder + L"\\lyrics.lrc")} });
	expect(lrc.value("timed", false) && lrc["lines"].size() == 3 && lrc["lines"][0]["text"] == "海へ行こう" && lrc["lines"][0]["start"] == 12.5 && lrc["lines"][0]["end"] == 20.0
		&& lrc["lines"][1]["text"] == "笑って" && lrc["lines"][2]["start"] == 70.0, "LRC (Shift_JIS) の時間と文を読める");
	{ std::ofstream file(folder + L"\\lyrics.txt", std::ios::binary); file << "一行目\n続き\n\n二行目\n"; }
	json plain = audio::tool_read_lyrics({ {"file", to_utf8(folder + L"\\lyrics.txt")} });
	expect(!plain.value("timed", true) && plain["lines"].size() == 3 && plain.contains("note") && !plain["lines"][0].contains("start")
		&& plain["lines"][0]["verse"] == 1 && plain["lines"][1]["verse"] == 1 && plain["lines"][2]["verse"] == 2, "時間の無い歌詞は、行と連の番号を返す");

	// 拍の格子から枠を作る
	g_objects.clear();
	g_info.frame_max = g_info.layer_max = 0;
	json slots = host_tools::run("create_cut_slots", { {"beat_grid", { {"beat_interval", 0.5}, {"first_beat", 0.25}, {"ranges", json::array({
		{ {"start", 0}, {"end", 8}, {"every_beats", 4} }, { {"start", 8}, {"end", 12}, {"every_beats", 2} } })} }} });
	json timeline = host_tools::run("get_timeline", json::object());
	bool grid_ok = slots.value("created", 0) == 8 && timeline["objects"].size() == 8;
	if (grid_ok) {
		std::vector<double> starts;
		for (const auto& object : timeline["objects"]) starts.push_back(object["start"].get<double>());
		std::sort(starts.begin(), starts.end());
		const double expected[] = { 0, 2.25, 4.25, 6.25, 8, 9.25, 10.25, 11.25 };
		for (int i = 0; i < 8; i++) if (std::abs(starts[i] - expected[i]) > 0.04) grid_ok = false;
	}
	if (!grid_ok) print("  " + slots.dump() + " " + timeline.dump());
	expect(grid_ok, "拍の格子から、区間ごとの細かさで枠を作れる");
	// 場面の組み直しの試算 (8個の枠を、4個・12個の区切りへ)
	json fewer = host_tools::run("retime_scenes", { {"cuts", {0, 3, 6, 9, 12}}, {"dry_run", true} });
	json more = host_tools::run("retime_scenes", { {"beat_grid", { {"beat_interval", 0.5}, {"first_beat", 0}, {"ranges", json::array({ { {"start", 0}, {"end", 12}, {"every_beats", 2} } })} }}, {"dry_run", true} });
	if (fewer.value("kept", 0) != 4 || more.value("added_empty_slots", 0) != 4) print("  " + fewer.dump() + " " + more.dump());
	expect(fewer.value("scenes_before", 0) == 8 && fewer.value("scenes_after", 0) == 4 && fewer.value("kept", 0) == 4 && fewer.value("removed", 0) == 4, "場面が多い時は、余りを消す試算になる");
	expect(more.value("scenes_after", 0) == 12 && more.value("kept", 0) == 8 && more.value("added_empty_slots", 0) == 4 && more.value("length", 0.0) == 12.0, "場面が足りない時は、空の枠を足す試算になる");
	expect(host_tools::run("get_timeline", json::object())["objects"].size() == 8 && host_tools::run("retime_scenes", json::object()).contains("error"), "試算では何も変えず、区切りが無い時はエラーになる");
	expect(host_tools::run("create_cut_slots", json::object()).contains("error") && host_tools::run("snap_cuts_to_beats", { {"first_beat", 0} }).contains("error"), "拍の指定が足りない時はエラーになる");
	g_objects.clear();
	g_info.frame_max = g_info.layer_max = 0;
}

// カタログの検索 (通信はせず、作った索引ファイルで確かめる)
void test_catalog() {
	print("カタログの検索");
	wchar_t temp[MAX_PATH];
	GetTempPathW(MAX_PATH, temp);
	std::wstring data = std::wstring(temp) + L"aidirector_test\\data\\", app = std::wstring(temp) + L"aidirector_test\\catalog_app\\";
	for (const std::wstring& folder : { std::wstring(temp) + L"aidirector_test", data, data + L"Script", app, app + L"catalog" }) CreateDirectoryW(folder.c_str(), nullptr);
	{ std::ofstream file(data + L"Script\\@Glitch_T.anm2"); file << "--"; }
	json index = json::array({
		{ {"id", "a.Glitch_T"}, {"name", "Glitch_T"}, {"type", "スクリプト"}, {"summary", "グリッチ風のエフェクト"}, {"tags", {"エフェクト", "グリッチ"}}, {"popularity", 10},
		  {"description", "色ずれとブロックノイズ。強さ=0〜100"}, {"version", json::array({ { {"version", "v1"}, {"file", json::array({ { {"path", "{scriptsDir}/@Glitch_T.anm2"} } })} } })} },
		{ {"id", "b.Blur"}, {"name", "放射ブラー"}, {"type", "フィルタプラグイン"}, {"summary", "放射状のブラー"}, {"tags", {"エフェクト", "ぼかし"}}, {"popularity", 50},
		  {"description", "http://example.com/guide.md"}, {"version", json::array({ { {"version", "v1"}, {"file", json::array({ { {"path", "{pluginsDir}/Blur/blur.auf2"} } })} } })} },
		{ {"id", "c.Lyric"}, {"name", "歌詞モーション"}, {"type", "スクリプト"}, {"summary", "リリックモーションを作る"}, {"tags", {"テキスト"}}, {"popularity", 30}, {"description", "x"} },
		{ {"id", "d.Glitch2"}, {"name", "ブロックグリッチ"}, {"type", "スクリプト"}, {"summary", "ブロック状のグリッチ"}, {"tags", {"グリッチ"}}, {"popularity", 99},
		  {"description", "x"}, {"version", json::array({ { {"version", "v1"}, {"file", json::array({ { {"path", "{scriptsDir}/../x.anm2"} }, { {"path", "{scriptsDir}/none.anm2"} } })} } })} },
	});
	{ std::ofstream file(app + L"catalog\\index.json", std::ios::binary); file << index.dump(); }
	{ std::ofstream file(app + L"installed.json", std::ios::binary); file << R"({"c.Lyric":"v1"})"; }
	catalog::set_folders(data, &app);

	json all = catalog::run("search_catalog", json::object());
	expect(all["total_matches"] == 4 && all["installed_total"] == 2 && all["packages"][0]["id"] == "d.Glitch2" && all.contains("available_tags"), "指定無しでは人気順の一覧とタグが返る");
	json glitch = catalog::run("search_catalog", { {"query", "グリッチ　ブロック"} });
	expect(glitch["total_matches"] == 2 && glitch["packages"][0]["id"] == "d.Glitch2" && glitch["packages"][0]["installed"] == false
		&& glitch["packages"][1]["id"] == "a.Glitch_T" && glitch["packages"][1]["installed"] == true, "検索語に多く当たる順に並び、ファイルがあるものが導入済みになる");
	json installed = catalog::run("search_catalog", { {"installed", "yes"} });
	expect(installed["total_matches"] == 2 && installed["packages"][0]["id"] == "c.Lyric", "ファイルの記録が無いものはカタログアプリの記録で導入済みになる");
	json filtered = catalog::run("search_catalog", { {"tags", {"ぼかし", "テキスト"}}, {"types", {"フィルタ"}}, {"installed", "no"} });
	expect(filtered["total_matches"] == 1 && filtered["packages"][0]["id"] == "b.Blur", "タグ・種類・未導入で絞り込める");
	json none = catalog::run("search_catalog", { {"query", "存在しない言葉"} });
	expect(none["total_matches"] == 0 && none.contains("note") && none.contains("available_tags"), "見つからない時はタグの一覧を添える");
	json guide = catalog::run("read_package_guide", { {"id", "A.glitch_t"}, {"max_chars", 500} });
	expect(guide.value("guide", "") == "色ずれとブロックノイズ。強さ=0〜100" && guide["installed"] == true && guide.contains("caution") && guide["page"] == "https://a2cw.sevenc7c.com/package/a.Glitch_T", "説明書を読める");
	json blocked = catalog::run("read_package_guide", { {"id", "b.Blur"} });
	expect(blocked.value("guide", "") == "http://example.com/guide.md", "GitHub以外のURLは取得せず、そのまま返す");
	expect(catalog::run("read_package_guide", { {"id", "none"} }).contains("error") && catalog::run("search_catalog", { {"installed", "maybe"} }).contains("error"), "不正な指定はエラーになる");
}

}

int wmain(int argc, wchar_t** argv) {
	SetConsoleOutputCP(CP_UTF8);
	g_info.width = 1920;
	g_info.height = 1080;
	g_info.rate = 30;
	g_info.scale = 1;
	g_info.sample_rate = 48000;
	g_info.select_range_start = g_info.select_range_end = -1;
	EDIT_HANDLE handle = make_edit_handle();
	host_tools::set_edit_handle(&handle);

	// aidirector_tests analyze <動画> : カットと場面の検出結果を表示する (実際の動画での確認用)
	if (argc >= 3 && wcscmp(argv[1], L"analyze") == 0) {
		std::atomic<bool> cancelled{ false };
		json result = media::tool_view_reference_video({ {"file", to_utf8(argv[2])}, {"count", 1}, {"detect_cuts", true} }, cancelled);
		result.erase("_images");
		print(result.dump());
		return 0;
	}
	// aidirector_tests music <音声か動画> : テンポ・拍・盛り上がりの解析結果を表示する
	if (argc >= 3 && wcscmp(argv[1], L"music") == 0) {
		std::atomic<bool> cancelled{ false };
		json request = { {"file", to_utf8(argv[2])} };
		if (argc >= 5) { request["start"] = _wtof(argv[3]); request["end"] = _wtof(argv[4]); request["timeline_start"] = _wtof(argv[3]); }
		print(audio::tool_analyze_music(request, cancelled).dump());
		return 0;
	}
	if (argc >= 3 && wcscmp(argv[1], L"lyrics") == 0) {
		print(audio::tool_read_lyrics({ {"file", to_utf8(argv[2])} }).dump(1));
		return 0;
	}
	// aidirector_tests catalog <データフォルダ> <ツール名> <入力JSON> : 実際の索引での確認用 (通信をすることがある)
	if (argc >= 5 && wcscmp(argv[1], L"catalog") == 0) {
		catalog::set_folders(argv[2]);
		print(catalog::run(to_utf8(argv[3]), json::parse(to_utf8(argv[4]), nullptr, false)).dump(1));
		return 0;
	}
	test_tools();
	test_media();
	test_catalog();
	test_audio();
	if (argc < 3) return g_failed ? 1 : 0;

	// 模擬APIサーバーを相手に、依頼→ツール呼び出し→結果返却→完了の往復を確認する
	print("[AIとの往復]");
	LlmConfig config;
	config.base_url = to_utf8(argv[1]);
	config.api_key = "test-key";
	if (argc >= 4 && wcscmp(argv[3], L"aws") == 0) {
		config.provider = "aws";
		config.workspace_id = "wrkspc_test";
		config.fallbacks = false;
	}
	Agent agent;
	static std::string g_agent_log;
	agent.log = [](const std::string& text) { g_agent_log += text + "\n"; print("  log: " + text.substr(0, 300)); };
	agent.run_tool = [](const std::string& name, const json& input) {
		if (name == "view_reference_video") {
			std::atomic<bool> cancelled{ false };
			json patched = input;
			patched["file"] = to_utf8(g_test_video);
			return media::tool_view_reference_video(patched, cancelled);
		}
		return host_tools::run(name, input);
	};
	json messages = json::array();
	messages.push_back({ {"role", "user"}, {"content",
		"<environment>\n" + host_tools::describe_environment() + "\n</environment>\n\n<current_state>\n" + host_tools::describe_current_state() + "\n</current_state>\n\n" + to_utf8(argv[2])} });
	std::string error;
	bool ok = agent.run(config, kSystemPrompt, host_tools::tool_definitions(), messages, error);
	expect(ok, "依頼が最後まで完了する");
	if (!ok) print("  error: " + error);
	json timeline = host_tools::run("get_timeline", json::object());
	print("  timeline: " + timeline.dump());
	expect(timeline["objects"].size() == 1 && timeline["objects"][0].value("text", "") == "ありがとう", "AIの指示どおりにオブジェクトが作成される");
	expect(messages.size() == 8, "会話履歴に往復が全て残る");

	// 失敗した場合は履歴が依頼前に戻る
	const std::string base_url = config.base_url;
	config.base_url += "/fail";
	messages.push_back({ {"role", "user"}, {"content", "失敗する依頼"} });
	ok = agent.run(config, kSystemPrompt, host_tools::tool_definitions(), messages, error);
	expect(!ok && messages.size() == 8, "APIエラー時は履歴を依頼前に戻して失敗を返す");
	print("  error: " + error);

	// 画像を何度も見ても、古い画像の省略で思考ブロックの署名エラーにならない
	config.base_url = base_url;
	auto count_thinking = [&]() {
		int count = 0;
		for (auto& message : messages) {
			if (message.value("role", "") != "assistant") continue;
			for (auto& part : message["content"]) if (part.value("type", "") == "thinking") count++;
		}
		return count;
	};
	messages.push_back({ {"role", "user"}, {"content", "画像を何度も見る"} });
	ok = agent.run(config, kSystemPrompt, host_tools::tool_definitions(), messages, error);
	expect(ok, "画像を15回見る依頼が、署名エラーなしで完了する");
	if (!ok) print("  error: " + error);
	expect(messages.size() == 8 + 1 + 15 * 2 + 1, "画像を見た往復が履歴に残る");
	expect(count_thinking() > 0, "省略より後の思考ブロックは残る");

	// 途中が書き換わって思考ブロックが無効になった会話 (旧版で壊れた状態) でも、次の依頼で復帰する
	messages[0]["content"] = messages[0]["content"].get<std::string>() + " ";
	messages.push_back({ {"role", "user"}, {"content", "壊れた履歴"} });
	g_agent_log.clear();
	ok = agent.run(config, kSystemPrompt, host_tools::tool_definitions(), messages, error);
	expect(ok, "署名エラーの後、思考ブロックを外してやり直し、完了する");
	if (!ok) print("  error: " + error);
	expect(g_agent_log.find("整え直して") != std::string::npos && count_thinking() == 0, "復帰した事が記録され、思考ブロックが残らない");
	return g_failed ? 1 : 0;
}
