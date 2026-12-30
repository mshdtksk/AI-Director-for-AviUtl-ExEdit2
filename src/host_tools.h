// AIから呼び出される「ツール」の実装 (AviUtl2本体の編集APIを操作する)
#pragma once
#include <windows.h>
#include <string>
#include <nlohmann/json.hpp>

struct EDIT_HANDLE;

using json = nlohmann::json;

namespace host_tools {

// AviUtl2 のデータフォルダを設定する (導入されたスクリプトの設定項目の定義を読む為)
void set_data_folder(const std::wstring& folder);

// 編集ハンドルを設定する (RegisterPluginで呼ぶ)
void set_edit_handle(EDIT_HANDLE* handle);

// AIに渡すツール定義 (Messages APIのtools配列)
json tool_definitions();

// 最初のメッセージに添える現在の編集環境の説明 (プロジェクト情報・利用可能なエフェクト・導入済みプラグイン)
// メインスレッドから呼ぶこと
std::string describe_environment();

// 依頼の度に添える現在の状態 (カーソル位置・選択中のオブジェクトなど)
// メインスレッドから呼ぶこと
std::string describe_current_state();

// ツールを実行する。メインスレッドから呼ぶこと。
// 失敗は例外ではなく {"error": "..."} で返す (AIが読んで修正出来るようにする)
json run(const std::string& name, const json& input);

// 現在のシーンの指定時間(秒)の映像の描画を本体に依頼する。メインスレッドから呼ぶこと。
// 描画が終わると本体のイベント通知スレッドから callback が呼ばれる (bufferはRGBA32bit)
bool request_scene_render(double seconds, void* param, void (*callback)(void* param, int frame, const void* buffer, int width, int height, int pitch));

// ツールがプロジェクトを書き換えるものか (ログ表示用)
bool is_editing_tool(const std::string& name);

}
