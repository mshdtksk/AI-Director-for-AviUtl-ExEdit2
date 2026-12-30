// AviUtl2 カタログの索引 (配布されているプラグイン・スクリプトの一覧) を検索するツール
// 本体のAPIは使わないので、ワーカースレッドから呼べる
#pragma once
#include <windows.h>
#include <string>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace catalog {

// data_folder : AviUtl2 のデータフォルダ (導入済みの判定と、索引の控えの保存先)
// catalog_app_folder : カタログアプリのデータフォルダ。nullptr なら %APPDATA%\aviutl2-catalog (テスト用に差し替えられる)
void set_folders(const std::wstring& data_folder, const std::wstring* catalog_app_folder = nullptr);

bool is_catalog_tool(const std::string& name);

// ツール search_catalog / read_package_guide の実行
json run(const std::string& name, const json& input);

}
