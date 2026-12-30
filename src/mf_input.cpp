//----------------------------------------------------------------------------
// MF Video Reader : AviUtl ExEdit2 用の入力プラグイン
//
// Windows標準の Media Foundation を使って、MP4 / MOV などの動画と音声を読み込む。
// AviUtl2 は標準では AVI / WAV / BMP / PNG / JPG / GIF しか読めない為、
// スマートフォンやカメラで撮った動画を素材として置けるようにする。
//
// - 映像は RGB 24bit、音声は PCM 16bit で本体に渡す
// - フレーム番号は「平均フレームレートでの時間」に直して、その時間を含むフレームを返す
//   (可変フレームレートの動画でも、時間どおりの絵になる)
// - 縦向きに撮った動画 (回転情報付き) は、正しい向きに回転して渡す
//----------------------------------------------------------------------------
#include <windows.h>
#include <mmreg.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <propvarutil.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

#include <aviutl2_sdk/input2.h>
#include <aviutl2_sdk/logger2.h>

using Microsoft::WRL::ComPtr;

#define EXPORT EXTERN_C __declspec(dllexport)

namespace {

LOG_HANDLE* g_logger = nullptr;
bool g_mf_started = false;

void log_warn(const std::wstring& message) {
	if (g_logger) g_logger->warn(g_logger, message.c_str());
}

// 呼び出されたスレッドでCOMを使えるようにする (本体のどのスレッドから呼ばれるか分からない為)
void ensure_com() {
	struct Guard {
		bool initialized = false;
		Guard() { initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
		~Guard() { if (initialized) CoUninitialize(); }
	};
	thread_local Guard guard;
}

struct MediaFile {
	std::mutex mutex;

	// 映像
	ComPtr<IMFSourceReader> video;
	BITMAPINFOHEADER video_format{};
	int rate = 0, scale = 0, frames = 0;
	int decode_width = 0, decode_height = 0;	// デコードされる画像の大きさ
	int rotation = 0;							// 表示する時に時計回りに回す角度 (0/90/180/270)
	ComPtr<IMFSample> sample;					// 最後に読んだフレーム
	double sample_start = 0, sample_end = -1;	// そのフレームが表示される時間の範囲 (秒)
	bool video_positioned = false;				// 読み進めればよい状態か (falseならシークが必要)
	std::vector<uint8_t> picture;				// 本体に渡す形 (下から上へ並んだ24bit) に直した画像
	int picture_frame = -1;

	// 音声
	ComPtr<IMFSourceReader> audio;
	WAVEFORMATEX audio_format{};
	int audio_samples = 0;
	long long audio_position = -1;				// 次に読み出されるサンプル番号 (-1ならシークが必要)
	long long audio_skip = 0;					// シーク後、読み捨てるサンプル数
	bool audio_sync = false;					// シーク直後で、位置合わせが必要か
	std::vector<uint8_t> audio_rest;			// デコード済みで未使用のデータ
};

double attribute_duration(IMFSourceReader* reader) {
	PROPVARIANT value;
	PropVariantInit(&value);
	double duration = 0;
	if (SUCCEEDED(reader->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &value)) && value.vt == VT_UI8) {
		duration = value.uhVal.QuadPart / 1e7;
	}
	PropVariantClear(&value);
	return duration;
}

bool seek(IMFSourceReader* reader, double seconds) {
	PROPVARIANT position;
	PropVariantInit(&position);
	position.vt = VT_I8;
	position.hVal.QuadPart = (LONGLONG)((std::max)(0.0, seconds) * 1e7);
	return SUCCEEDED(reader->SetCurrentPosition(GUID_NULL, position));
}

ComPtr<IMFSourceReader> create_reader(LPCWSTR file, bool for_video) {
	ComPtr<IMFAttributes> attributes;
	ComPtr<IMFSourceReader> reader;
	MFCreateAttributes(&attributes, 1);
	// 色変換 (YUV→RGB) をリーダーに任せる
	if (for_video) attributes->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
	if (FAILED(MFCreateSourceReaderFromURL(file, attributes.Get(), &reader))) return nullptr;
	reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
	DWORD stream = for_video ? (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM : (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM;
	if (FAILED(reader->SetStreamSelection(stream, TRUE))) return nullptr;
	return reader;
}

bool open_video(MediaFile& file, LPCWSTR path) {
	ComPtr<IMFSourceReader> reader = create_reader(path, true);
	if (!reader) return false;
	const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
	ComPtr<IMFMediaType> native;
	if (FAILED(reader->GetNativeMediaType(stream, 0, &native))) return false;
	UINT32 rate = 0, scale = 0;
	MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &rate, &scale);
	if (rate == 0 || scale == 0 || (double)rate / scale > 1000.0 || (double)rate / scale < 0.5) {
		rate = 30;
		scale = 1;
	}
	// 回転情報。MF_MT_VIDEO_ROTATION は「反時計回りに何度回っているか」なので、表示する時は同じ角度だけ時計回りに戻す
	UINT32 rotation = MFGetAttributeUINT32(native.Get(), MF_MT_VIDEO_ROTATION, 0) % 360;
	if (rotation % 90 != 0) rotation = 0;

	ComPtr<IMFMediaType> type;
	MFCreateMediaType(&type);
	type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
	if (FAILED(reader->SetCurrentMediaType(stream, nullptr, type.Get()))) return false;
	ComPtr<IMFMediaType> current;
	if (FAILED(reader->GetCurrentMediaType(stream, &current))) return false;
	UINT32 width = 0, height = 0;
	MFGetAttributeSize(current.Get(), MF_MT_FRAME_SIZE, &width, &height);
	if (width == 0 || height == 0 || width > 16384 || height > 16384) return false;

	// リーダーが既に回転を済ませている場合 (出力の回転情報が消えている・縦横が入れ替わっている) は回さない
	UINT32 native_width = 0, native_height = 0;
	MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &native_width, &native_height);
	bool swapped = (rotation == 90 || rotation == 270) && native_width != native_height && width == native_height && height == native_width;
	if (swapped) rotation = 0;

	double duration = attribute_duration(reader.Get());
	file.video = reader;
	file.rate = (int)rate;
	file.scale = (int)scale;
	file.frames = (std::max)(1, (int)std::floor(duration * rate / scale + 0.5));
	file.decode_width = (int)width;
	file.decode_height = (int)height;
	file.rotation = (int)rotation;
	bool turned = rotation == 90 || rotation == 270;
	BITMAPINFOHEADER& format = file.video_format;
	format.biSize = sizeof(BITMAPINFOHEADER);
	format.biWidth = turned ? (LONG)height : (LONG)width;
	format.biHeight = turned ? (LONG)width : (LONG)height;	// 正の値 = 下から上へ並ぶ
	format.biPlanes = 1;
	format.biBitCount = 24;
	format.biCompression = BI_RGB;
	format.biSizeImage = (DWORD)(((format.biWidth * 3 + 3) & ~3) * format.biHeight);
	return true;
}

bool open_audio(MediaFile& file, LPCWSTR path) {
	ComPtr<IMFSourceReader> reader = create_reader(path, false);
	if (!reader) return false;
	const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM;
	ComPtr<IMFMediaType> type;
	MFCreateMediaType(&type);
	type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
	type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
	type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
	if (FAILED(reader->SetCurrentMediaType(stream, nullptr, type.Get()))) return false;
	ComPtr<IMFMediaType> current;
	if (FAILED(reader->GetCurrentMediaType(stream, &current))) return false;
	UINT32 channels = MFGetAttributeUINT32(current.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0);
	UINT32 sample_rate = MFGetAttributeUINT32(current.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
	UINT32 bits = MFGetAttributeUINT32(current.Get(), MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
	if (channels == 0 || sample_rate == 0 || bits != 16) return false;

	WAVEFORMATEX& format = file.audio_format;
	format.wFormatTag = WAVE_FORMAT_PCM;
	format.nChannels = (WORD)channels;
	format.nSamplesPerSec = sample_rate;
	format.wBitsPerSample = 16;
	format.nBlockAlign = (WORD)(channels * 2);
	format.nAvgBytesPerSec = sample_rate * format.nBlockAlign;
	format.cbSize = 0;
	file.audio = reader;
	file.audio_samples = (int)(std::min)(2000000000.0, attribute_duration(reader.Get()) * sample_rate);
	return file.audio_samples > 0;
}

// 最後に読んだフレームを、本体に渡す形 (下から上へ並んだ24bit。必要なら回転) に直す
bool convert_picture(MediaFile& file) {
	if (!file.sample) return false;
	ComPtr<IMFMediaBuffer> buffer;
	if (FAILED(file.sample->ConvertToContiguousBuffer(&buffer))) return false;
	const int sw = file.decode_width, sh = file.decode_height;
	const int ow = file.video_format.biWidth, oh = file.video_format.biHeight;
	const size_t out_stride = (size_t)((ow * 3 + 3) & ~3);
	file.picture.resize(out_stride * oh);

	// 先頭行へのポインタと1行の幅 (下から上へ並ぶ場合は負) を得る
	ComPtr<IMF2DBuffer> buffer2d;
	BYTE* top = nullptr;
	LONG pitch = 0;
	BYTE* locked = nullptr;
	bool is_2d = SUCCEEDED(buffer.As(&buffer2d)) && SUCCEEDED(buffer2d->Lock2D(&top, &pitch));
	if (!is_2d) {
		DWORD length = 0;
		if (FAILED(buffer->Lock(&locked, nullptr, &length)) || length < (size_t)sw * sh * 4) {
			if (locked) buffer->Unlock();
			return false;
		}
		top = locked;
		pitch = sw * 4;
	}
	const int rotation = file.rotation;
	for (int oy = 0; oy < oh; oy++) {
		// 出力は下から上へ並べる
		uint8_t* out = file.picture.data() + (size_t)(oh - 1 - oy) * out_stride;
		if (rotation == 0) {
			const BYTE* source = top + (ptrdiff_t)oy * pitch;
			for (int ox = 0; ox < ow; ox++, source += 4, out += 3) {
				out[0] = source[0];
				out[1] = source[1];
				out[2] = source[2];
			}
			continue;
		}
		for (int ox = 0; ox < ow; ox++, out += 3) {
			int sx, sy;
			if (rotation == 90) {			// 時計回りに90度
				sx = oy;
				sy = sh - 1 - ox;
			} else if (rotation == 180) {
				sx = sw - 1 - ox;
				sy = sh - 1 - oy;
			} else {						// 時計回りに270度
				sx = sw - 1 - oy;
				sy = ox;
			}
			const BYTE* source = top + (ptrdiff_t)sy * pitch + (size_t)sx * 4;
			out[0] = source[0];
			out[1] = source[1];
			out[2] = source[2];
		}
	}
	if (is_2d) buffer2d->Unlock2D();
	else buffer->Unlock();
	return true;
}

// time (秒) を含むフレームまで読み進める
bool read_frame_at(MediaFile& file, double time) {
	const double frame_length = (double)file.scale / file.rate;
	// 既に読んであるフレームの範囲内ならそのまま使う
	if (file.sample && time >= file.sample_start && time < file.sample_end) return true;
	// 少し先なら読み進め、手前や離れた場所ならシークする (シークは手前のキーフレームに飛ぶ)
	bool forward = file.video_positioned && file.sample && time >= file.sample_end && time - file.sample_end < 2.0;
	if (!forward) {
		if (!seek(file.video.Get(), time)) return false;
		file.sample.Reset();
		file.sample_end = -1;
		file.video_positioned = true;
	}
	for (int guard = 0; guard < 100000; guard++) {
		DWORD flags = 0;
		LONGLONG timestamp = 0;
		ComPtr<IMFSample> sample;
		HRESULT hr = file.video->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &timestamp, &sample);
		if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
			file.video_positioned = false;
			return false;
		}
		if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
			// 終端より後ろを要求された場合は、最後のフレームを返す
			file.video_positioned = false;
			return file.sample != nullptr;
		}
		if (!sample) continue;
		LONGLONG length = 0;
		sample->GetSampleDuration(&length);
		file.sample = sample;
		file.sample_start = timestamp / 1e7;
		file.sample_end = file.sample_start + (length > 0 ? length / 1e7 : frame_length);
		if (file.sample_end > time) return true;
	}
	return false;
}

INPUT_HANDLE func_open(LPCWSTR path) {
	if (!g_mf_started) return nullptr;
	ensure_com();
	auto file = new MediaFile();
	bool has_video = open_video(*file, path);
	bool has_audio = open_audio(*file, path);
	if (!has_video && !has_audio) {
		delete file;
		return nullptr;
	}
	return file;
}

bool func_close(INPUT_HANDLE handle) {
	ensure_com();
	delete (MediaFile*)handle;
	return true;
}

bool func_info_get(INPUT_HANDLE handle, INPUT_INFO* info) {
	auto file = (MediaFile*)handle;
	if (!file || !info) return false;
	info->flag = 0;
	if (file->video) {
		info->flag |= INPUT_INFO::FLAG_VIDEO;
		info->rate = file->rate;
		info->scale = file->scale;
		info->n = file->frames;
		info->format = &file->video_format;
		info->format_size = sizeof(BITMAPINFOHEADER);
	}
	if (file->audio) {
		info->flag |= INPUT_INFO::FLAG_AUDIO;
		info->audio_n = file->audio_samples;
		info->audio_format = &file->audio_format;
		info->audio_format_size = sizeof(WAVEFORMATEX);
	}
	return true;
}

int func_read_video(INPUT_HANDLE handle, int frame, void* buffer) {
	auto file = (MediaFile*)handle;
	if (!file || !file->video || !buffer) return 0;
	ensure_com();
	std::lock_guard<std::mutex> lock(file->mutex);
	frame = (std::clamp)(frame, 0, file->frames - 1);
	if (frame != file->picture_frame) {
		// フレームの表示時間の中央で探す (時間の丸め誤差で隣のフレームにならないように)
		double time = (frame + 0.5) * file->scale / file->rate;
		if (!read_frame_at(*file, time) || !convert_picture(*file)) return 0;
		file->picture_frame = frame;
	}
	memcpy(buffer, file->picture.data(), file->picture.size());
	return (int)file->picture.size();
}

int func_read_audio(INPUT_HANDLE handle, int start, int length, void* buffer) {
	auto file = (MediaFile*)handle;
	if (!file || !file->audio || !buffer || length <= 0) return 0;
	ensure_com();
	std::lock_guard<std::mutex> lock(file->mutex);
	const int block = file->audio_format.nBlockAlign;
	const int sample_rate = (int)file->audio_format.nSamplesPerSec;
	uint8_t* out = (uint8_t*)buffer;
	memset(out, 0, (size_t)length * block);
	if (start < 0) return length;

	// 続きでない位置を要求された時はシークする
	if (file->audio_position != start) {
		if (!seek(file->audio.Get(), (double)start / sample_rate)) return length;
		file->audio_rest.clear();
		file->audio_skip = 0;
		file->audio_sync = true;
	}
	int filled = 0;
	bool end = false;
	while (filled < length && !end) {
		if (!file->audio_rest.empty()) {
			size_t available = file->audio_rest.size() / block;
			// シークで手前に着地した分は読み捨てる
			size_t skip = (size_t)(std::min)((long long)available, file->audio_skip);
			file->audio_skip -= (long long)skip;
			size_t take = (std::min)(available - skip, (size_t)(length - filled));
			memcpy(out + (size_t)filled * block, file->audio_rest.data() + skip * block, take * block);
			filled += (int)take;
			file->audio_rest.erase(file->audio_rest.begin(), file->audio_rest.begin() + (skip + take) * block);
			continue;
		}
		DWORD flags = 0;
		LONGLONG timestamp = 0;
		ComPtr<IMFSample> sample;
		HRESULT hr = file->audio->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &timestamp, &sample);
		if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
			end = true;
			break;
		}
		if (!sample) continue;
		if (file->audio_sync) {
			// シーク後に最初に届いたデータの位置と、要求された位置のずれを合わせる
			file->audio_sync = false;
			long long position = std::llround(timestamp * (double)sample_rate / 1e7);
			long long expected = (long long)start + filled;
			if (position < expected) {
				file->audio_skip = expected - position;
			} else if (position > expected) {
				// 要求位置より後ろに着地した分は無音のままにする
				filled += (int)(std::min)(position - expected, (long long)(length - filled));
			}
		}
		ComPtr<IMFMediaBuffer> media;
		BYTE* data = nullptr;
		DWORD size = 0;
		if (FAILED(sample->ConvertToContiguousBuffer(&media)) || FAILED(media->Lock(&data, nullptr, &size))) continue;
		file->audio_rest.assign(data, data + size - size % block);
		media->Unlock();
	}
	// 終端に達した場合は、次回はシークから始める
	file->audio_position = end ? -1 : (long long)start + length;
	return length;
}

INPUT_PLUGIN_TABLE g_table = {
	INPUT_PLUGIN_TABLE::FLAG_VIDEO | INPUT_PLUGIN_TABLE::FLAG_AUDIO,
	L"MF Video Reader",
	L"動画・音声ファイル (Media Foundation)\0*.mp4;*.mov;*.m4v;*.3gp;*.3g2;*.wmv;*.asf;*.mkv;*.webm;*.mts;*.m2ts;*.ts;*.m4a;*.mp3;*.aac;*.wma;*.flac\0",
	L"MF Video Reader 1.0 (Windows標準の Media Foundation で MP4 / MOV などを読み込みます)",
	func_open,
	func_close,
	func_info_get,
	func_read_video,
	func_read_audio,
	nullptr,
};

}

EXPORT INPUT_PLUGIN_TABLE* GetInputPluginTable(void) {
	return &g_table;
}

EXPORT bool InitializePlugin(DWORD) {
	g_mf_started = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
	if (!g_mf_started) log_warn(L"Media Foundation を初期化出来ません。Windows N エディションの場合は「メディア機能パック」が必要です。");
	return true;
}

EXPORT void UninitializePlugin() {
	if (g_mf_started) MFShutdown();
	g_mf_started = false;
}

EXPORT void InitializeLogger(LOG_HANDLE* logger) {
	g_logger = logger;
}
