// 参考動画からのフレーム抽出と、画像のJPEG化
// (Windows標準の Media Foundation と WIC を使う。外部ツールは不要)
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace media {

enum class PixelOrder { BGRX, RGBA };

// 上から下へ並んだ32bit画像を、長辺がmax_side以下になるよう縮小してJPEG(base64)にする。失敗時は空文字
// rotation : 時計回りに回す角度 (0/90/180/270)
std::string encode_jpeg_base64(const uint8_t* pixels, int width, int height, int pitch, PixelOrder order, int max_side, int rotation = 0);

// 写真の撮影時の向き (EXIF) から、正しい向きにする為に時計回りに回す角度 (0/90/180/270) を返す
int photo_rotation(const std::wstring& file);

// ツール view_reference_video の実装。ワーカースレッドから呼べる (本体のAPIは使わない)
// 画像は結果の "_images" ([{label, media_type, data}]) に入る
json tool_view_reference_video(const json& input, const std::atomic<bool>& cancelled);

// ツール view_media_files の実装。写真・動画の素材の中身を縮小画像で返す。ワーカースレッドから呼べる
json tool_view_media_files(const json& input, const std::atomic<bool>& cancelled);

}
