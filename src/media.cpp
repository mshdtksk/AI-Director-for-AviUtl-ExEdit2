// 参考動画からのフレーム抽出と、画像のJPEG化
#include <windows.h>
#include <wincrypt.h>
#include <wincodec.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <propvarutil.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <vector>

#include "media.h"
#include "util.h"

using Microsoft::WRL::ComPtr;

namespace media {

namespace {

const int kMaxFramesPerCall = 16;
const double kMaxCutScanSeconds = 900.0;	// カット検出で走査する長さの上限

json error(const std::string& message) {
	return json{ {"error", message} };
}

// このスレッドでCOMとMedia Foundationを使えるようにする
struct MediaSession {
	bool com = false, mf = false;
	MediaSession() {
		HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		com = SUCCEEDED(hr);	// 既に別のモードで初期化済み (RPC_E_CHANGED_MODE) の場合はそのまま使う
		mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
	}
	~MediaSession() {
		if (mf) MFShutdown();
		if (com) CoUninitialize();
	}
};

std::string base64(const BYTE* data, DWORD size) {
	DWORD length = 0;
	if (!CryptBinaryToStringA(data, size, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &length)) return {};
	std::string text(length, '\0');
	if (!CryptBinaryToStringA(data, size, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, text.data(), &length)) return {};
	text.resize(length);
	return text;
}

// 動画を1フレームずつ読む為のリーダー
class VideoReader {
public:
	double duration = 0, fps = 0;
	int source_width = 0, source_height = 0;	// 元の解像度
	int width = 0, height = 0;					// 読み出す解像度
	int rotation = 0;							// 表示する時に時計回りに回す角度 (縦向きに撮った動画は90や270)

	// max_side : 読み出す画像の長辺の上限 (デコード時に縮小する)
	bool open(const std::wstring& file, int max_side, std::string& message) {
		ComPtr<IMFAttributes> attributes;
		MFCreateAttributes(&attributes, 2);
		// 色変換と縮小をリーダーに任せる
		attributes->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
		HRESULT hr = MFCreateSourceReaderFromURL(file.c_str(), attributes.Get(), &reader_);
		if (FAILED(hr)) {
			message = "動画ファイルを開けません。Windowsが標準で再生出来ない形式の可能性があります (mp4 / mov / wmv / avi などに対応)。";
			return false;
		}
		reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
		if (FAILED(reader_->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE))) {
			message = "このファイルには映像がありません。";
			return false;
		}
		ComPtr<IMFMediaType> native;
		if (FAILED(reader_->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native))) {
			message = "映像の形式を取得出来ません。";
			return false;
		}
		UINT32 w = 0, h = 0, rate = 0, scale = 0;
		MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &w, &h);
		MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &rate, &scale);
		source_width = (int)w;
		source_height = (int)h;
		fps = scale ? (double)rate / scale : 0;
		rotation = (int)(MFGetAttributeUINT32(native.Get(), MF_MT_VIDEO_ROTATION, 0) % 360);
		if (rotation % 90 != 0) rotation = 0;
		if (w == 0 || h == 0) {
			message = "映像の解像度を取得出来ません。";
			return false;
		}

		PROPVARIANT value;
		PropVariantInit(&value);
		if (SUCCEEDED(reader_->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &value)) && value.vt == VT_UI8) {
			duration = value.uhVal.QuadPart / 1e7;
		}
		PropVariantClear(&value);

		// 縮小した解像度で受け取る (駄目な場合は元の解像度で受け取り、JPEG化の時に縮小する)
		double ratio = (std::min)(1.0, (double)max_side / (std::max)(w, h));
		UINT32 scaled_w = (std::max)(2u, (UINT32)std::lround(w * ratio) & ~1u);
		UINT32 scaled_h = (std::max)(2u, (UINT32)std::lround(h * ratio) & ~1u);
		if (!set_output(scaled_w, scaled_h) && !set_output(w, h)) {
			message = "映像をデコード出来ません (対応するコーデックがWindowsに入っていない可能性があります)。";
			return false;
		}
		return true;
	}

	bool seek(double seconds) {
		PROPVARIANT position;
		PropVariantInit(&position);
		position.vt = VT_I8;
		position.hVal.QuadPart = (LONGLONG)((std::max)(0.0, seconds) * 1e7);
		HRESULT hr = reader_->SetCurrentPosition(GUID_NULL, position);
		return SUCCEEDED(hr);
	}

	// 次のフレームを読む。pixelsには上から下へ並んだBGRX画像 (pitch = width*4) が入る。終端・失敗時はfalse
	bool read(std::vector<uint8_t>& pixels, double& time, double& frame_duration) {
		for (int attempt = 0; attempt < 64; attempt++) {
			DWORD flags = 0;
			LONGLONG timestamp = 0;
			ComPtr<IMFSample> sample;
			HRESULT hr = reader_->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &timestamp, &sample);
			if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR))) return false;
			if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) update_output_size();
			if (!sample) continue;	// ストリームの切り替わり等。次を読む
			LONGLONG length = 0;
			sample->GetSampleDuration(&length);
			time = timestamp / 1e7;
			frame_duration = length > 0 ? length / 1e7 : (fps > 0 ? 1.0 / fps : 0.033);
			return copy_pixels(sample.Get(), pixels);
		}
		return false;
	}

private:
	bool set_output(UINT32 w, UINT32 h) {
		ComPtr<IMFMediaType> type;
		MFCreateMediaType(&type);
		type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
		type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
		MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, w, h);
		if (FAILED(reader_->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, type.Get()))) return false;
		return update_output_size();
	}

	bool update_output_size() {
		ComPtr<IMFMediaType> type;
		if (FAILED(reader_->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &type))) return false;
		UINT32 w = 0, h = 0;
		MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h);
		width = (int)w;
		height = (int)h;
		// RGB32は下から上へ並ぶ場合がある (ストライドが負)
		stride_ = (LONG)MFGetAttributeUINT32(type.Get(), MF_MT_DEFAULT_STRIDE, (UINT32)(w * 4));
		return w > 0 && h > 0;
	}

	bool copy_pixels(IMFSample* sample, std::vector<uint8_t>& pixels) {
		ComPtr<IMFMediaBuffer> buffer;
		if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
		pixels.resize((size_t)width * height * 4);
		const size_t row = (size_t)width * 4;
		ComPtr<IMF2DBuffer> buffer2d;
		if (SUCCEEDED(buffer.As(&buffer2d))) {
			// Lock2Dは先頭行へのポインタと(負になり得る)ピッチを返すので、並び順を気にせずコピー出来る
			BYTE* scanline = nullptr;
			LONG pitch = 0;
			if (FAILED(buffer2d->Lock2D(&scanline, &pitch))) return false;
			for (int y = 0; y < height; y++) memcpy(pixels.data() + y * row, scanline + (ptrdiff_t)y * pitch, row);
			buffer2d->Unlock2D();
			return true;
		}
		BYTE* data = nullptr;
		DWORD length = 0;
		if (FAILED(buffer->Lock(&data, nullptr, &length))) return false;
		bool ok = length >= row * height;
		if (ok) {
			for (int y = 0; y < height; y++) {
				const BYTE* source = stride_ < 0 ? data + (size_t)(height - 1 - y) * row : data + (size_t)y * row;
				memcpy(pixels.data() + y * row, source, row);
			}
		}
		buffer->Unlock();
		return ok;
	}

	ComPtr<IMFSourceReader> reader_;
	LONG stride_ = 0;
};

// 画面を16x9のブロックに分けた平均輝度 (カット検出用の特徴)
void signature(const std::vector<uint8_t>& pixels, int width, int height, uint8_t out[144]) {
	for (int by = 0; by < 9; by++) {
		for (int bx = 0; bx < 16; bx++) {
			int x0 = bx * width / 16, x1 = (std::max)(x0 + 1, (bx + 1) * width / 16);
			int y0 = by * height / 9, y1 = (std::max)(y0 + 1, (by + 1) * height / 9);
			unsigned sum = 0, count = 0;
			// 間引いて集計する
			for (int y = y0; y < y1; y += 2) {
				const uint8_t* p = pixels.data() + ((size_t)y * width + x0) * 4;
				for (int x = x0; x < x1; x += 2, p += 8) {
					sum += (p[2] * 77 + p[1] * 150 + p[0] * 29) >> 8;
					count++;
				}
			}
			out[by * 16 + bx] = (uint8_t)(count ? sum / count : 0);
		}
	}
}

// 画面が大きく切り替わる時間 (カット) を探す
// shots には、カットで区切った各場面の {start, end, motion, flash} が入る
//   motion : 場面の中の動きの大きさ (still / slow / fast)
//   flash  : 場面の始まりが白や黒で飛んでいる場合に white / black
json detect_cuts(const std::wstring& file, double from, double to, const std::atomic<bool>& cancelled, bool& truncated, json& shots) {
	json cuts = json::array();
	shots = json::array();
	double shot_start = from, difference_sum = 0, first_luma = -1, last_time = from;
	int difference_count = 0;
	auto close_shot = [&](double end) {
		if (end - shot_start < 0.001) return;
		double average = difference_count ? difference_sum / difference_count : 0;
		json shot = { {"start", std::round(shot_start * 100.0) / 100.0}, {"end", std::round(end * 100.0) / 100.0},
			{"motion", average < 1.5 ? "still" : average < 9.0 ? "slow" : "fast"} };
		if (first_luma >= 215) shot["flash"] = "white";
		else if (first_luma >= 0 && first_luma <= 16) shot["flash"] = "black";
		shots.push_back(std::move(shot));
	};
	VideoReader reader;
	std::string message;
	if (!reader.open(file, 160, message)) return cuts;
	if (from > 0) reader.seek(from);
	std::vector<uint8_t> pixels;
	uint8_t previous[144], current[144];
	bool has_previous = false;
	double time = 0, length = 0, last_cut = -10;
	double limit = (std::min)(to, from + kMaxCutScanSeconds);
	for (int count = 0; reader.read(pixels, time, length); count++) {
		if ((count & 31) == 0 && cancelled) break;
		if (time < from) continue;
		if (time >= limit) {
			truncated = time < to - 0.5;
			break;
		}
		signature(pixels, reader.width, reader.height, current);
		unsigned luma = 0;
		for (int i = 0; i < 144; i++) luma += current[i];
		last_time = time + length;
		if (has_previous) {
			unsigned difference = 0;
			for (int i = 0; i < 144; i++) difference += (unsigned)std::abs((int)current[i] - (int)previous[i]);
			// 平均で輝度が大きく変わった箇所をカットとみなす (近接した検出はまとめる)
			if (difference / 144.0 > 24.0 && time - last_cut > 0.25) {
				cuts.push_back(std::round(time * 100.0) / 100.0);
				last_cut = time;
				close_shot(time);
				shot_start = time;
				difference_sum = 0;
				difference_count = 0;
				first_luma = luma / 144.0;
			} else {
				difference_sum += difference / 144.0;
				difference_count++;
			}
		} else {
			first_luma = luma / 144.0;
		}
		memcpy(previous, current, sizeof(previous));
		has_previous = true;
	}
	close_shot(last_time);
	return cuts;
}

}

namespace {

// WICの画像を、長辺がmax_side以下になるよう縮小してJPEG(base64)にする
std::string encode_source(IWICImagingFactory* factory, ComPtr<IWICBitmapSource> source, int max_side) {
	std::string result;
	UINT source_width = 0, source_height = 0;
	if (FAILED(source->GetSize(&source_width, &source_height)) || source_width == 0 || source_height == 0) return result;
	const int width = (int)source_width, height = (int)source_height;
	{
		ComPtr<IStream> stream;
		ComPtr<IWICBitmapEncoder> encoder;
		ComPtr<IWICBitmapFrameEncode> frame;
		ComPtr<IPropertyBag2> options;
		ComPtr<IWICFormatConverter> converter;
		bool ok = true;
		if (ok) {
			int longer = (std::max)(width, height);
			if (longer > max_side) {
				ComPtr<IWICBitmapScaler> scaler;
				UINT w = (std::max)(1, width * max_side / longer), h = (std::max)(1, height * max_side / longer);
				if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && SUCCEEDED(scaler->Initialize(source.Get(), w, h, WICBitmapInterpolationModeFant))) {
					source = scaler;
				}
			}
			// JPEGは透明度を持てないので24bitに変換する
			ok = SUCCEEDED(factory->CreateFormatConverter(&converter))
				&& SUCCEEDED(converter->Initialize(source.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom));
		}
		ok = ok && SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))
			&& SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder))
			&& SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))
			&& SUCCEEDED(encoder->CreateNewFrame(&frame, &options));
		if (ok) {
			PROPBAG2 option{};
			wchar_t name[] = L"ImageQuality";
			option.pstrName = name;
			VARIANT quality;
			VariantInit(&quality);
			quality.vt = VT_R4;
			quality.fltVal = 0.82f;
			options->Write(1, &option, &quality);
			WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
			ok = SUCCEEDED(frame->Initialize(options.Get()))
				&& SUCCEEDED(frame->SetPixelFormat(&format))
				&& SUCCEEDED(frame->WriteSource(converter.Get(), nullptr))
				&& SUCCEEDED(frame->Commit())
				&& SUCCEEDED(encoder->Commit());
		}
		if (ok) {
			HGLOBAL memory = nullptr;
			STATSTG stat{};
			if (SUCCEEDED(GetHGlobalFromStream(stream.Get(), &memory)) && SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME))) {
				if (auto data = (const BYTE*)GlobalLock(memory)) {
					result = base64(data, (DWORD)stat.cbSize.QuadPart);
					GlobalUnlock(memory);
				}
			}
		}
	}
	return result;
}

}

std::string encode_jpeg_base64(const uint8_t* pixels, int width, int height, int pitch, PixelOrder order, int max_side, int rotation) {
	if (!pixels || width <= 0 || height <= 0) return {};
	HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	std::string result;
	{
		ComPtr<IWICImagingFactory> factory;
		ComPtr<IWICBitmap> bitmap;
		if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))
			&& SUCCEEDED(factory->CreateBitmapFromMemory(width, height,
				order == PixelOrder::BGRX ? GUID_WICPixelFormat32bppBGR : GUID_WICPixelFormat32bppRGBA,
				pitch, (UINT)pitch * height, const_cast<BYTE*>(pixels), &bitmap))) {
			ComPtr<IWICBitmapSource> source = bitmap;
			ComPtr<IWICBitmapFlipRotator> rotator;
			WICBitmapTransformOptions transform = rotation == 90 ? WICBitmapTransformRotate90 : rotation == 180 ? WICBitmapTransformRotate180 : rotation == 270 ? WICBitmapTransformRotate270 : WICBitmapTransformRotate0;
			if (transform != WICBitmapTransformRotate0 && SUCCEEDED(factory->CreateBitmapFlipRotator(&rotator)) && SUCCEEDED(rotator->Initialize(source.Get(), transform))) {
				source = rotator;
			}
			result = encode_source(factory.Get(), source, max_side);
		}
	}
	if (SUCCEEDED(init)) CoUninitialize();
	return result;
}

namespace {

std::string lower_extension(const std::wstring& file) {
	size_t dot = file.find_last_of(L'.');
	size_t slash = file.find_last_of(L"\\/");
	if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return {};
	std::string extension = to_utf8(file.substr(dot + 1));
	for (char& c : extension) c = (char)tolower((unsigned char)c);
	return extension;
}

bool one_of(const std::string& value, std::initializer_list<const char*> list) {
	for (const char* item : list) if (value == item) return true;
	return false;
}

std::string file_name(const std::string& path) {
	size_t slash = path.find_last_of("\\/");
	return slash == std::string::npos ? path : path.substr(slash + 1);
}

// 写真を読み込んで縮小画像にする。撮影時の向き (EXIF) があれば、見た目どおりに回転する
bool view_photo(const std::wstring& file, int max_side, json& entry, std::string& jpeg) {
	ComPtr<IWICImagingFactory> factory;
	ComPtr<IWICBitmapDecoder> decoder;
	ComPtr<IWICBitmapFrameDecode> frame;
	if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return false;
	if (FAILED(factory->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) return false;
	if (FAILED(decoder->GetFrame(0, &frame))) return false;
	ComPtr<IWICBitmapSource> source = frame;

	// 大きな写真は先に縮小してから回転する (回転は画像全体をメモリに持つ為)
	UINT w = 0, h = 0;
	frame->GetSize(&w, &h);
	UINT longer = (std::max)(w, h);
	if (longer > (UINT)max_side) {
		ComPtr<IWICBitmapScaler> scaler;
		UINT sw = (std::max)(1u, w * max_side / longer), sh = (std::max)(1u, h * max_side / longer);
		if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && SUCCEEDED(scaler->Initialize(source.Get(), sw, sh, WICBitmapInterpolationModeFant))) source = scaler;
	}
	int orientation = 1;
	ComPtr<IWICMetadataQueryReader> metadata;
	if (SUCCEEDED(frame->GetMetadataQueryReader(&metadata))) {
		PROPVARIANT value;
		PropVariantInit(&value);
		for (LPCWSTR query : { L"/app1/ifd/{ushort=274}", L"/ifd/{ushort=274}" }) {
			if (SUCCEEDED(metadata->GetMetadataByName(query, &value)) && value.vt == VT_UI2) {
				orientation = value.uiVal;
				break;
			}
			PropVariantClear(&value);
		}
		PropVariantClear(&value);
	}
	WICBitmapTransformOptions transform = WICBitmapTransformRotate0;
	switch (orientation) {
		case 2: transform = WICBitmapTransformFlipHorizontal; break;
		case 3: transform = WICBitmapTransformRotate180; break;
		case 4: transform = WICBitmapTransformFlipVertical; break;
		case 5: transform = (WICBitmapTransformOptions)(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal); break;
		case 6: transform = WICBitmapTransformRotate90; break;
		case 7: transform = (WICBitmapTransformOptions)(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal); break;
		case 8: transform = WICBitmapTransformRotate270; break;
	}
	if (transform != WICBitmapTransformRotate0) {
		ComPtr<IWICBitmapFlipRotator> rotator;
		if (SUCCEEDED(factory->CreateBitmapFlipRotator(&rotator)) && SUCCEEDED(rotator->Initialize(source.Get(), transform))) {
			source = rotator;
			// AviUtl2は撮影時の向きの情報を反映しない (実機で確認済み) ので、配置する側で回転が必要
			int rotation = orientation == 3 ? 180 : orientation == 6 ? 90 : orientation == 8 ? 270 : 0;
			if (rotation) {
				entry["rotation_needed"] = rotation;
				entry["note"] = "この画像は撮影時の向きの情報に合わせて回転して表示しています。AviUtl2はこの情報を反映せず横倒しのまま置くので、配置したら標準描画の「Z軸回転」を " + std::to_string(rotation) + " にしてください。width / height は回転前の値です。";
			} else {
				entry["note"] = "この画像は撮影時の向きの情報 (反転を含む) に合わせて表示しています。AviUtl2はこの情報を反映しないので、配置後に view_project_frames で向きを確かめてください。";
			}
		}
	}
	entry["kind"] = "photo";
	entry["width"] = w;
	entry["height"] = h;
	jpeg = encode_source(factory.Get(), source, max_side);
	return !jpeg.empty();
}

// 動画リーダーを目的の時間まで進めて、その時間のフレームを読む
bool read_frame_at(VideoReader& reader, double target, double& position, std::vector<uint8_t>& pixels, double& time) {
	if (reader.duration > 0) target = (std::clamp)(target, 0.0, (std::max)(0.0, reader.duration - 0.05));
	// 近い場所は読み進め、離れている時だけシークする (シークはキーフレーム単位で手前に飛ぶ)
	if (target < position || target - position > 4.0) {
		if (!reader.seek(target)) return false;
	}
	double length = 0;
	for (int guard = 0; guard < 2000 && reader.read(pixels, time, length); guard++) {
		position = time;
		if (time + length > target) return true;
	}
	return false;
}

}

int photo_rotation(const std::wstring& file) {
	HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	int orientation = 1;
	{
		ComPtr<IWICImagingFactory> factory;
		ComPtr<IWICBitmapDecoder> decoder;
		ComPtr<IWICBitmapFrameDecode> frame;
		ComPtr<IWICMetadataQueryReader> metadata;
		if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))
			&& SUCCEEDED(factory->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))
			&& SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetMetadataQueryReader(&metadata))) {
			PROPVARIANT value;
			PropVariantInit(&value);
			for (LPCWSTR query : { L"/app1/ifd/{ushort=274}", L"/ifd/{ushort=274}" }) {
				if (SUCCEEDED(metadata->GetMetadataByName(query, &value)) && value.vt == VT_UI2) {
					orientation = value.uiVal;
					break;
				}
				PropVariantClear(&value);
			}
			PropVariantClear(&value);
		}
	}
	if (SUCCEEDED(init)) CoUninitialize();
	return orientation == 3 ? 180 : orientation == 6 ? 90 : orientation == 8 ? 270 : 0;
}

json tool_view_media_files(const json& input, const std::atomic<bool>& cancelled) {
	const int kMaxFiles = 12, kMaxImages = 16;
	if (!input.contains("files") || !input["files"].is_array() || input["files"].empty()) {
		return error("files (見たい素材ファイルのフルパスの配列) を指定してください。");
	}
	if ((int)input["files"].size() > kMaxFiles) {
		return error("files は1回に" + std::to_string(kMaxFiles) + "個までです。複数回に分けてください。");
	}
	// 写真と動画を仕分ける
	struct Item { std::string path; std::wstring file; bool video; size_t index; };	// index : 結果の何番目か (入力順を保つ)
	std::vector<Item> items;
	json files = json::array();
	int videos = 0, photos = 0;
	for (const auto& value : input["files"]) {
		if (!value.is_string()) continue;
		Item item{ value.get<std::string>(), to_wide(value.get<std::string>()), false, files.size() };
		std::string extension = lower_extension(item.file);
		DWORD attributes = GetFileAttributesW(item.file.c_str());
		if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
			files.push_back({ {"file", item.path}, {"error", "ファイルが存在しません。"} });
			continue;
		}
		if (one_of(extension, { "wav", "mp3", "m4a", "aac", "flac", "ogg", "wma", "opus" })) {
			files.push_back({ {"file", item.path}, {"kind", "audio"}, {"error", "音声の中身は確認出来ません。長さは get_media_info で分かります。"} });
			continue;
		}
		item.video = !one_of(extension, { "jpg", "jpeg", "jpe", "png", "bmp", "gif", "tif", "tiff", "webp", "heic", "heif", "avif", "jxr", "ico" });
		(item.video ? videos : photos)++;
		files.push_back(nullptr);	// 後で埋める
		items.push_back(std::move(item));
	}
	// 動画1本あたりの枚数 (全体が上限に収まるように減らす)
	int per_video = (std::clamp)(input.value("frames_per_video", 2), 1, 4);
	while (per_video > 1 && photos + videos * per_video > kMaxImages) per_video--;
	int total = photos + videos * per_video;
	int max_side = total <= 2 ? 1024 : total <= 6 ? 768 : 512;

	MediaSession session;
	json images = json::array();
	for (const Item& item : items) {
		if (cancelled) return error("ユーザーが中止しました。");
		json entry = { {"file", item.path} };
		std::string name = file_name(item.path);
		if (!item.video) {
			std::string jpeg;
			if (view_photo(item.file, max_side, entry, jpeg)) {
				images.push_back({ {"label", "素材 " + name + " (写真)"}, {"media_type", "image/jpeg"}, {"data", jpeg} });
			} else {
				entry["error"] = "画像を読み込めません (Windowsが標準で開けない形式の可能性があります)。";
			}
			files[item.index] = std::move(entry);
			continue;
		}
		VideoReader reader;
		std::string message;
		if (!session.mf || !reader.open(item.file, max_side, message)) {
			entry["error"] = message.empty() ? "動画を開けません。" : message;
			files[item.index] = std::move(entry);
			continue;
		}
		entry["kind"] = "video";
		entry["width"] = reader.rotation % 180 ? reader.source_height : reader.source_width;
		entry["height"] = reader.rotation % 180 ? reader.source_width : reader.source_height;
		entry["duration"] = std::round(reader.duration * 100.0) / 100.0;
		json shown = json::array();
		std::vector<uint8_t> pixels;
		double position = -1e9;
		for (int index = 0; index < per_video; index++) {
			if (cancelled) return error("ユーザーが中止しました。");
			// 動画を等分した各区間の中央を見る (長さが分からない時は先頭のみ)
			double target = reader.duration > 0 ? (index + 0.5) * reader.duration / per_video : 0.0;
			double time = 0;
			if (!read_frame_at(reader, target, position, pixels, time)) continue;
			std::string jpeg = encode_jpeg_base64(pixels.data(), reader.width, reader.height, reader.width * 4, PixelOrder::BGRX, max_side, reader.rotation);
			if (jpeg.empty()) continue;
			char label[48];
			snprintf(label, sizeof(label), " (動画 %.2f秒)", time);
			images.push_back({ {"label", "素材 " + name + label}, {"media_type", "image/jpeg"}, {"data", jpeg} });
			shown.push_back(std::round(time * 100.0) / 100.0);
			if (reader.duration <= 0) break;
		}
		if (shown.empty()) entry["error"] = "フレームを取り出せませんでした。";
		else entry["frame_times"] = shown;
		files[item.index] = std::move(entry);
	}
	json result = { {"files", files} };
	if (!images.empty()) result["_images"] = images;
	return result;
}

json tool_view_reference_video(const json& input, const std::atomic<bool>& cancelled) {
	if (!input.contains("file") || !input["file"].is_string()) {
		return error("file (参考動画のフルパス) を指定してください。");
	}
	std::string path = input["file"].get<std::string>();
	std::wstring file = to_wide(path);
	if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) {
		return error("ファイルが存在しません。パスをユーザーに確認してください。");
	}

	// 見たい時間の一覧を決める
	std::vector<double> times;
	if (input.contains("times") && input["times"].is_array()) {
		for (const auto& value : input["times"]) {
			if (value.is_number()) times.push_back(value.get<double>());
		}
	}
	bool explicit_times = !times.empty();
	if ((int)times.size() > kMaxFramesPerCall) {
		return error("times は1回に" + std::to_string(kMaxFramesPerCall) + "個までです。複数回に分けてください。");
	}
	// 枚数が少ないほど大きな画像で返す (文字の形や細部を見たい時は枚数を絞る)
	int count = explicit_times ? (int)times.size() : (std::clamp)(input.value("count", 8), 1, kMaxFramesPerCall);
	int max_side = count <= 4 ? 1024 : count <= 8 ? 768 : 512;

	MediaSession session;
	if (!session.mf) return error("Media Foundation を初期化出来ません。");
	VideoReader reader;
	std::string message;
	if (!reader.open(file, max_side, message)) return error(message);

	double range_start = (std::max)(0.0, input.contains("start") && input["start"].is_number() ? input["start"].get<double>() : 0.0);
	double range_end = input.contains("end") && input["end"].is_number() ? input["end"].get<double>() : reader.duration;
	if (reader.duration > 0) range_end = (std::min)(range_end, reader.duration);
	if (range_end <= range_start) range_end = range_start + 1.0;
	if (!explicit_times) {
		// 範囲を等分した各区間の中央を見る
		for (int i = 0; i < count; i++) times.push_back(range_start + (i + 0.5) * (range_end - range_start) / count);
	}
	std::sort(times.begin(), times.end());

	json result = {
		{"file", path},
		{"duration", std::round(reader.duration * 100.0) / 100.0},
		{"width", reader.rotation % 180 ? reader.source_height : reader.source_width},
		{"height", reader.rotation % 180 ? reader.source_width : reader.source_height},
		{"fps", std::round(reader.fps * 100.0) / 100.0},
		{"note", "音声は解析出来ません。映像のみです。"},
	};
	json images = json::array(), shown = json::array();
	std::vector<uint8_t> pixels;
	double position = -1e9;	// 直前に読んだフレームの時間
	for (double target : times) {
		if (cancelled) return error("ユーザーが中止しました。");
		double time = 0;
		if (!read_frame_at(reader, target, position, pixels, time)) continue;
		std::string data = encode_jpeg_base64(pixels.data(), reader.width, reader.height, reader.width * 4, PixelOrder::BGRX, max_side, reader.rotation);
		if (data.empty()) continue;
		char label[64];
		snprintf(label, sizeof(label), "参考動画 %.2f秒", time);
		images.push_back({ {"label", label}, {"media_type", "image/jpeg"}, {"data", data} });
		shown.push_back(std::round(time * 100.0) / 100.0);
	}
	if (images.empty()) return error("フレームを取り出せませんでした。");
	result["frame_times"] = shown;

	if (input.value("detect_cuts", false)) {
		bool truncated = false;
		json shots;
		result["cuts"] = detect_cuts(file, explicit_times ? 0.0 : range_start, explicit_times ? reader.duration : range_end, cancelled, truncated, shots);
		result["shots"] = shots;
		if (truncated) result["cuts_note"] = "長い動画の為、カット検出は先頭から15分までです。続きは start / end を指定してください。";
		if (cancelled) return error("ユーザーが中止しました。");
	}
	result["_images"] = images;
	return result;
}

}
