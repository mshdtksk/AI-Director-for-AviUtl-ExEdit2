// 入力プラグイン (MFVideoReader.aui2) の単体検証
//
// usage: mfinput_test read <aui2のパス> <動画ファイル> <出力フォルダ> [フレーム番号...]
//          情報を表示し、指定フレームを BMP に書き出し、音声の読み出しを確かめる
//        mfinput_test synth <出力mp4> <回転角度>
//          回転情報付きの検証用動画を合成する (左上に白い四角、色は1秒ごとに 赤→緑→青)
#include <windows.h>
#include <mmreg.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include <aviutl2_sdk/input2.h>

static bool synth(const wchar_t* path, int rotation) {
	const int width = 640, height = 360, fps = 30, frames = 90;
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	MFStartup(MF_VERSION);
	IMFSinkWriter* writer = nullptr;
	if (FAILED(MFCreateSinkWriterFromURL(path, nullptr, nullptr, &writer))) return false;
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
	if (rotation) out->SetUINT32(MF_MT_VIDEO_ROTATION, rotation);
	MFCreateMediaType(&in);
	in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
	in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	in->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)(width * 4));
	MFSetAttributeSize(in, MF_MT_FRAME_SIZE, width, height);
	MFSetAttributeRatio(in, MF_MT_FRAME_RATE, fps, 1);
	MFSetAttributeRatio(in, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
	DWORD stream = 0;
	bool ok = SUCCEEDED(writer->AddStream(out, &stream)) && SUCCEEDED(writer->SetInputMediaType(stream, in, nullptr)) && SUCCEEDED(writer->BeginWriting());
	const LONGLONG duration = 10000000LL / fps;
	for (int index = 0; index < frames && ok; index++) {
		IMFMediaBuffer* buffer = nullptr;
		IMFSample* sample = nullptr;
		MFCreateMemoryBuffer(width * height * 4, &buffer);
		BYTE* data = nullptr;
		buffer->Lock(&data, nullptr, nullptr);
		uint32_t* pixels = (uint32_t*)data;
		int scene = index / 30;
		uint32_t background = scene == 0 ? 0xffc02020 : scene == 1 ? 0xff20a020 : 0xff2020c0;
		// フレーム番号が分かるように、番号に応じた位置へ黄色い四角を置く
		int box = 100 + index * 5;
		for (int y = 0; y < height; y++) {
			for (int x = 0; x < width; x++) {
				uint32_t color = background;
				if (x < 80 && y < 60) color = 0xffffffff;
				else if (x >= box && x < box + 40 && y >= 250 && y < 290) color = 0xffffff00;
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
	writer->Release();
	MFShutdown();
	return ok;
}

static void save_bmp(const std::wstring& path, const BITMAPINFOHEADER& format, const std::vector<uint8_t>& pixels, int size) {
	BITMAPFILEHEADER header{};
	header.bfType = 0x4d42;
	header.bfOffBits = sizeof(header) + sizeof(BITMAPINFOHEADER);
	header.bfSize = header.bfOffBits + size;
	FILE* file = _wfopen(path.c_str(), L"wb");
	if (!file) return;
	fwrite(&header, sizeof(header), 1, file);
	fwrite(&format, sizeof(BITMAPINFOHEADER), 1, file);
	fwrite(pixels.data(), 1, size, file);
	fclose(file);
}

int wmain(int argc, wchar_t** argv) {
	if (argc >= 4 && wcscmp(argv[1], L"synth") == 0) {
		bool ok = synth(argv[2], _wtoi(argv[3]));
		printf("synth %s\n", ok ? "ok" : "FAILED");
		return ok ? 0 : 1;
	}
	if (argc < 5 || wcscmp(argv[1], L"read") != 0) {
		printf("usage: mfinput_test read <aui2> <file> <outdir> [frames...]\n");
		return 2;
	}
	HMODULE module = LoadLibraryW(argv[2]);
	if (!module) { printf("FAIL LoadLibrary %lu\n", GetLastError()); return 1; }
	auto get_table = (INPUT_PLUGIN_TABLE* (*)())GetProcAddress(module, "GetInputPluginTable");
	auto initialize = (bool (*)(DWORD))GetProcAddress(module, "InitializePlugin");
	auto uninitialize = (void (*)())GetProcAddress(module, "UninitializePlugin");
	if (!get_table || !initialize || !uninitialize) { printf("FAIL exports\n"); return 1; }
	initialize(2012300);
	INPUT_PLUGIN_TABLE* table = get_table();
	INPUT_HANDLE handle = table->func_open(argv[3]);
	if (!handle) { printf("FAIL open\n"); return 1; }
	INPUT_INFO info{};
	table->func_info_get(handle, &info);
	int failed = 0;
	if (info.flag & INPUT_INFO::FLAG_VIDEO) {
		printf("video: %dx%d %dbit rate=%d/%d frames=%d (%.2fs)\n", (int)info.format->biWidth, (int)info.format->biHeight, info.format->biBitCount,
			info.rate, info.scale, info.n, (double)info.n * info.scale / info.rate);
		std::vector<uint8_t> pixels(info.format->biSizeImage);
		for (int i = 5; i < argc; i++) {
			int frame = _wtoi(argv[i]);
			LARGE_INTEGER t0, t1, frequency;
			QueryPerformanceFrequency(&frequency);
			QueryPerformanceCounter(&t0);
			int size = table->func_read_video(handle, frame, pixels.data());
			QueryPerformanceCounter(&t1);
			printf("  frame %d: %d bytes, %.0f ms\n", frame, size, (t1.QuadPart - t0.QuadPart) * 1000.0 / frequency.QuadPart);
			if (size != (int)info.format->biSizeImage) { printf("  FAIL size\n"); failed++; continue; }
			save_bmp(std::wstring(argv[4]) + L"\\frame" + std::to_wstring(frame) + L".bmp", *info.format, pixels, size);
		}
	} else {
		printf("video: none\n");
	}
	if (info.flag & INPUT_INFO::FLAG_AUDIO) {
		const WAVEFORMATEX& wave = *info.audio_format;
		printf("audio: %dHz %dch %dbit samples=%d (%.2fs)\n", (int)wave.nSamplesPerSec, wave.nChannels, wave.wBitsPerSample, info.audio_n, (double)info.audio_n / wave.nSamplesPerSec);
		const int chunk = wave.nSamplesPerSec / 10;
		std::vector<short> first(chunk * wave.nChannels), again(chunk * wave.nChannels), next(chunk * wave.nChannels);
		auto rms = [&](const std::vector<short>& data) { double sum = 0; for (short v : data) sum += (double)v * v; return std::sqrt(sum / data.size()); };
		// 途中の位置を読み、続きを読み、もう一度同じ位置を読んで同じ内容になるかを確かめる
		int position = (std::min)(info.audio_n / 2, (int)wave.nSamplesPerSec * 3);
		int a = table->func_read_audio(handle, position, chunk, first.data());
		int b = table->func_read_audio(handle, position + chunk, chunk, next.data());
		int c = table->func_read_audio(handle, 0, chunk, again.data());
		int d = table->func_read_audio(handle, position, chunk, again.data());
		int different = 0;
		for (size_t i = 0; i < first.size(); i++) if (first[i] != again[i]) different++;
		printf("  read at %d: %d %d %d %d samples, rms %.0f / %.0f, reread differs in %d of %d values\n", position, a, b, c, d, rms(first), rms(next), different, (int)first.size());
		if (a != chunk || d != chunk || different != 0) { printf("  FAIL audio\n"); failed++; }
		// 終端をまたぐ読み出し
		int e = table->func_read_audio(handle, info.audio_n - chunk / 2, chunk, again.data());
		printf("  read across end: %d samples\n", e);
	} else {
		printf("audio: none\n");
	}
	table->func_close(handle);
	uninitialize();
	printf(failed ? "FAILED\n" : "done\n");
	return failed ? 1 : 0;
}
