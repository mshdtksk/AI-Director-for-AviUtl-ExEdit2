// BGM の解析 (テンポ・拍の位置・盛り上がり) と、歌詞・字幕ファイルの読み込み
// 本体のAPIは使わないので、ワーカースレッドから呼べる
#pragma once
#include <windows.h>
#include <atomic>
#include <string>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace audio {

// ツール analyze_music の実装。音声・動画ファイルの音から、テンポ・拍・盛り上がりの区切りを求める
json tool_analyze_music(const json& input, const std::atomic<bool>& cancelled);

// ツール read_lyrics の実装。時間付きの歌詞・字幕ファイル (.srt / .lrc / .vtt) や、歌詞のテキストを読む
json tool_read_lyrics(const json& input);

}
