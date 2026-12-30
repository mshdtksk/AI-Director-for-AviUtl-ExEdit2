// BGM の解析 (テンポ・拍の位置・盛り上がり) と、歌詞・字幕ファイルの読み込み
// 音声の読み込みは Windows 標準の Media Foundation を使う。外部ツールは不要
#include "audio.h"
#include "util.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace audio {
namespace {

const double kPi = 3.14159265358979323846;
const int kWindow = 1024, kHop = 512;
const int kChromaWindow = 4096, kChromaEvery = 8;	// 音の高さ (調) は、長い窓で 8 コマごとに調べる
const double kMaxSeconds = 20 * 60.0;

json error(const std::string& message) {
	return json{ {"error", message} };
}

double round_to(double value, double unit) {
	return std::round(value / unit) * unit;
}

struct MediaSession {
	bool com = false, mf = false;
	MediaSession() {
		com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
		mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
	}
	~MediaSession() {
		if (mf) MFShutdown();
		if (com) CoUninitialize();
	}
};

// 長さが2のべき乗の複素数列をその場でフーリエ変換する
void fft(std::vector<float>& re, std::vector<float>& im) {
	const size_t n = re.size();
	for (size_t i = 1, j = 0; i < n; i++) {
		size_t bit = n >> 1;
		for (; j & bit; bit >>= 1) j ^= bit;
		j ^= bit;
		if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
	}
	for (size_t len = 2; len <= n; len <<= 1) {
		double angle = -2.0 * kPi / (double)len;
		float wr = (float)std::cos(angle), wi = (float)std::sin(angle);
		for (size_t i = 0; i < n; i += len) {
			float cr = 1.0f, ci = 0.0f;
			for (size_t k = 0; k < len / 2; k++) {
				size_t a = i + k, b = i + k + len / 2;
				float xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
				re[b] = re[a] - xr; im[b] = im[a] - xi;
				re[a] += xr; im[a] += xi;
				float next = cr * wr - ci * wi;
				ci = cr * wi + ci * wr;
				cr = next;
			}
		}
	}
}

// 1コマ (約23ms) ごとの特徴
struct Features {
	double rate = 0;				// 解析に使ったサンプリング周波数
	double duration = 0;
	std::vector<float> flux;		// 音の立ち上がりの強さ
	std::vector<float> low_flux;	// 低音 (バスドラムなど) の立ち上がり
	std::vector<float> rms;			// 音量
	std::vector<float> centroid;	// 音色の明るさ (スペクトルの重心, Hz)
	std::vector<std::array<float, 12>> chroma;	// 12音階ごとの強さ (kChromaEvery コマごと。0 = ド)
	double frames_per_second() const { return rate / kHop; }
	double time_of(double frame) const { return (frame * kHop + kWindow / 2) / rate; }
};

bool extract_features(const std::wstring& file, double from, double to, const std::atomic<bool>& cancelled, Features& out, std::string& message) {
	ComPtr<IMFSourceReader> reader;
	if (FAILED(MFCreateSourceReaderFromURL(file.c_str(), nullptr, &reader))) {
		message = "音声を開けませんでした (Windowsが対応していない形式か、ファイルが壊れています)。";
		return false;
	}
	reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
	if (FAILED(reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) {
		message = "このファイルには音声が入っていません。";
		return false;
	}
	ComPtr<IMFMediaType> wanted;
	MFCreateMediaType(&wanted);
	wanted->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
	wanted->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
	wanted->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
	ComPtr<IMFMediaType> actual;
	if (FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, wanted.Get()))
		|| FAILED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &actual))) {
		message = "音声をデコード出来ませんでした (Windowsが対応していないコーデックです)。";
		return false;
	}
	UINT32 channels = 0, source_rate = 0, bits = 0;
	actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
	actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &source_rate);
	actual->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
	if (channels < 1 || source_rate < 8000 || bits != 16) {
		message = "音声の形式を扱えません。";
		return false;
	}
	if (from > 0) {
		PROPVARIANT position;
		PropVariantInit(&position);
		position.vt = VT_I8;
		position.hVal.QuadPart = (LONGLONG)(from * 10000000.0);
		reader->SetCurrentPosition(GUID_NULL, position);
	}
	// モノラルにして、約22kHzまで間引く (拍の検出にはそれで足りる)
	const int step = (std::max)(1, (int)std::lround(source_rate / 22050.0));
	out.rate = (double)source_rate / step;
	std::vector<float> hann(kWindow);
	for (int i = 0; i < kWindow; i++) hann[i] = (float)(0.5 - 0.5 * std::cos(2.0 * kPi * i / (kWindow - 1)));
	const int bins = kWindow / 2;
	const int low_bins = (std::max)(2, (int)(150.0 * kWindow / out.rate) + 1);
	std::vector<float> previous(bins, 0.0f), re(kWindow), im(kWindow);
	std::vector<float> long_hann(kChromaWindow), long_re(kChromaWindow), long_im(kChromaWindow), long_mag(kChromaWindow / 2);
	for (int i = 0; i < kChromaWindow; i++) long_hann[i] = (float)(0.5 - 0.5 * std::cos(2.0 * kPi * i / (kChromaWindow - 1)));
	std::vector<float> pending;
	size_t consumed = 0;
	double sum = 0;
	int in_step = 0;
	long long total_source_samples = 0;
	const long long limit_samples = (long long)((std::min)(to - from, kMaxSeconds) * source_rate);
	bool first_frame = true;

	auto process = [&]() {
		while (pending.size() - consumed >= (size_t)kWindow) {
			double energy = 0;
			for (int i = 0; i < kWindow; i++) {
				float sample = pending[consumed + i];
				energy += (double)sample * sample;
				re[i] = sample * hann[i];
				im[i] = 0.0f;
			}
			fft(re, im);
			double flux = 0, low = 0, weighted = 0, total = 0;
			for (int k = 1; k < bins; k++) {
				float linear = std::sqrt(re[k] * re[k] + im[k] * im[k]);
				weighted += (double)linear * k;
				total += linear;
				float magnitude = std::log1p(1000.0f * linear / kWindow);
				float rise = magnitude - previous[k];
				if (rise > 0 && !first_frame) {
					flux += rise;
					if (k < low_bins) low += rise;
				}
				previous[k] = magnitude;
			}
			first_frame = false;
			out.flux.push_back((float)flux);
			out.low_flux.push_back((float)low);
			out.rms.push_back((float)std::sqrt(energy / kWindow));
			out.centroid.push_back(total > 0 ? (float)(weighted / total * out.rate / kWindow) : 0.0f);
			// 音の高さ : スペクトルの山を 12 音階に振り分ける
			if ((out.flux.size() - 1) % kChromaEvery == 0) {
				std::array<float, 12> tones{};
				// 今のコマで終わる、直前の kChromaWindow サンプルを使う
				if (consumed + kWindow >= (size_t)kChromaWindow) {
					const size_t from = consumed + kWindow - kChromaWindow;
					for (int i = 0; i < kChromaWindow; i++) { long_re[i] = pending[from + i] * long_hann[i]; long_im[i] = 0.0f; }
					fft(long_re, long_im);
					const double hz = out.rate / kChromaWindow;
					const int low_bin = (std::max)(2, (int)(65.0 / hz)), high_bin = (std::min)(kChromaWindow / 2 - 2, (int)(2100.0 / hz));
					for (int k = low_bin - 1; k <= high_bin + 1; k++) long_mag[k] = std::sqrt(long_re[k] * long_re[k] + long_im[k] * long_im[k]);
					for (int k = low_bin; k <= high_bin; k++) {
						if (long_mag[k] <= long_mag[k - 1] || long_mag[k] < long_mag[k + 1]) continue;
						int tone = (int)std::lround(12.0 * std::log2(k * hz / 261.6256));
						tones[((tone % 12) + 12) % 12] += std::sqrt(long_mag[k]);
					}
				}
				out.chroma.push_back(tones);
			}
			consumed += kHop;
		}
		if (consumed > 65536) {
			// 音の高さを調べる長い窓の分は残す
			pending.erase(pending.begin(), pending.begin() + (consumed - kChromaWindow));
			consumed = kChromaWindow;
		}
	};

	bool finished = false;
	while (!finished) {
		if (cancelled) {
			message = "ユーザーが中止しました。";
			return false;
		}
		DWORD flags = 0;
		ComPtr<IMFSample> sample;
		if (FAILED(reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &sample))) break;
		if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
		if (!sample) continue;
		ComPtr<IMFMediaBuffer> buffer;
		if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) continue;
		BYTE* data = nullptr;
		DWORD length = 0;
		if (FAILED(buffer->Lock(&data, nullptr, &length))) continue;
		const int16_t* samples = (const int16_t*)data;
		size_t count = length / (2 * channels);
		for (size_t i = 0; i < count; i++) {
			double mixed = 0;
			for (UINT32 c = 0; c < channels; c++) mixed += samples[i * channels + c];
			sum += mixed / channels / 32768.0;
			if (++in_step == step) {
				pending.push_back((float)(sum / step));
				sum = 0;
				in_step = 0;
			}
			if (++total_source_samples >= limit_samples) { finished = true; break; }
		}
		buffer->Unlock();
		process();
	}
	out.duration = (double)total_source_samples / source_rate;
	if (out.flux.size() < 200) {
		message = "音声が短すぎて解析出来ません (5秒以上必要です)。";
		return false;
	}
	return true;
}

double interpolate(const std::vector<float>& values, double position) {
	if (position < 0 || position >= (double)values.size() - 1) return 0;
	size_t index = (size_t)position;
	double t = position - index;
	return values[index] * (1 - t) + values[index + 1] * t;
}

double percentile(std::vector<double> values, double ratio) {
	if (values.empty()) return 0;
	size_t index = (size_t)((values.size() - 1) * ratio);
	std::nth_element(values.begin(), values.begin() + index, values.end());
	return values[index];
}

// 拍の間隔 (コマ数) と最初の拍の位置を求める
struct Beat {
	double period = 0, phase = 0, confidence = 0;
};

Beat find_beat(const Features& features, std::vector<float>& onset) {
	const std::vector<float>& flux = features.flux;
	const int n = (int)flux.size();
	const double fps = features.frames_per_second();
	// まわりの平均より飛び出した分だけを残す (鳴り続ける音は拍の手掛かりにならない)
	onset.assign(n, 0.0f);
	const int around = (std::max)(4, (int)(0.4 * fps));
	std::vector<double> prefix(n + 1, 0.0);
	for (int i = 0; i < n; i++) prefix[i + 1] = prefix[i] + flux[i];
	for (int i = 0; i < n; i++) {
		int a = (std::max)(0, i - around), b = (std::min)(n, i + around + 1);
		double mean = (prefix[b] - prefix[a]) / (b - a);
		onset[i] = (float)(std::max)(0.0, flux[i] - mean);
	}
	std::vector<float> smooth(n);
	for (int i = 0; i < n; i++) {
		float left = onset[(std::max)(0, i - 1)], right = onset[(std::min)(n - 1, i + 1)];
		smooth[i] = 0.25f * left + 0.5f * onset[i] + 0.25f * right;
	}
	onset = smooth;
	double mean = 0;
	for (float value : onset) mean += value;
	mean /= n;
	if (mean <= 1e-9) return {};

	// 自己相関でおおよそのテンポを求める (50〜210BPM。120BPM前後を少し優先する)
	const int min_lag = (std::max)(2, (int)(fps * 60.0 / 210.0)), max_lag = (std::min)(n / 4, (int)(fps * 60.0 / 50.0));
	// 平均を引いてから相関を取る (引かないと、どの間隔でも同じくらいの値になって差が埋もれる)
	std::vector<float> centered(n);
	for (int i = 0; i < n; i++) centered[i] = onset[i] - (float)mean;
	auto correlation = [&](int lag) {
		if (lag >= n) return 0.0;
		double total = 0;
		for (int i = 0; i + lag < n; i++) total += (double)centered[i] * centered[i + lag];
		return total / (n - lag);
	};
	std::vector<double> ac((size_t)max_lag * 8 + 2, 0.0);
	std::vector<char> known(ac.size(), 0);
	auto cached = [&](int lag) {
		if (lag >= (int)ac.size()) return 0.0;
		if (!known[lag]) { ac[lag] = correlation(lag); known[lag] = 1; }
		return ac[lag];
	};
	double best_score = -1;
	int best_lag = 0;
	for (int lag = min_lag; lag <= max_lag; lag++) {
		double bpm = 60.0 * fps / lag;
		double prior = std::exp(-0.5 * std::pow(std::log2(bpm / 125.0) / 0.9, 2.0));
		// 本当の拍の間隔なら、その整数倍のずれでも音の立ち上がりが重なる。
		// 1.5拍のような間隔 (シンコペーションで強く出やすい) は、倍数の半分が拍から外れるので点が下がる
		double total = 0;
		int used = 0;
		for (int multiple = 1; multiple <= 8 && lag * multiple < n / 2; multiple++, used++) total += cached(lag * multiple);
		double score = (used ? total / used : 0.0) * prior;
		if (score > best_score) { best_score = score; best_lag = lag; }
	}
	if (getenv("AIDIRECTOR_AUDIO_DEBUG")) {
		double unit = atof(getenv("AIDIRECTOR_AUDIO_DEBUG")) * fps;
		double zero = correlation(0);
		for (int m = 1; m <= 32; m++) fprintf(stderr, "%d:%.2f ", m, correlation((int)std::lround(unit * m)) / zero);
		fprintf(stderr, "\n");
	}
	if (best_lag == 0) return {};

	// 拍の位置に櫛を当てて、間隔と位置を細かく合わせる (曲の最後までずれないように)
	auto comb = [&](double period, double phase) {
		double total = 0;
		int count = 0;
		for (double position = phase; position < n - 1; position += period, count++) total += interpolate(onset, position);
		return count ? total / count : 0.0;
	};
	Beat best;
	double best_comb = -1;
	for (int i = -80; i <= 80; i++) {
		double period = best_lag * (1.0 + i * 0.0005);
		for (double phase = 0; phase < period; phase += 0.5) {
			double score = comb(period, phase);
			if (score > best_comb) { best_comb = score; best.period = period; best.phase = phase; }
		}
	}
	Beat refined = best;
	for (int i = -40; i <= 40; i++) {
		double period = best.period * (1.0 + i * 0.00002);
		for (double shift = -1.5; shift <= 1.5; shift += 0.25) {
			double phase = best.phase + shift;
			double score = comb(period, phase);
			if (score > best_comb) { best_comb = score; refined.period = period; refined.phase = phase; }
		}
	}
	// 拍と拍の真ん中にも同じくらい音が立ち上がっているなら、倍のテンポ (細かい方の拍) を採る
	{
		double fps_bpm = 60.0 * fps / refined.period;
		double on = comb(refined.period, refined.phase), off = comb(refined.period, refined.phase + refined.period / 2);
		if (fps_bpm * 2 <= 200.0 && off >= on * 0.6) {
			refined.period /= 2;
			best_comb = (on + off) / 2;
		}
	}
	while (refined.phase < 0) refined.phase += refined.period;
	while (refined.phase >= refined.period) refined.phase -= refined.period;
	refined.confidence = best_comb / mean;
	return refined;
}

// 12音階の強さから調を推定する (Krumhansl-Kessler の音階の型との相関)
struct Key { int tonic = -1; bool minor = false; double score = 0, margin = 0; };
Key find_key(const Features& features, int from_frame, int to_frame) {
	double tones[12] = {};
	double total = 0;
	for (size_t k = 0; k < features.chroma.size(); k++) {
		int frame = (int)k * kChromaEvery;
		if (frame < from_frame || frame >= to_frame) continue;
		for (int t = 0; t < 12; t++) { tones[t] += features.chroma[k][t]; total += features.chroma[k][t]; }
	}
	Key key;
	if (total <= 0) return key;
	static const double kMajor[12] = { 6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88 };
	static const double kMinor[12] = { 6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17 };
	auto correlate = [&](const double* profile, int tonic) {
		double mean_a = 0, mean_b = 0;
		for (int i = 0; i < 12; i++) { mean_a += tones[i]; mean_b += profile[i]; }
		mean_a /= 12; mean_b /= 12;
		double ab = 0, aa = 0, bb = 0;
		for (int i = 0; i < 12; i++) {
			double a = tones[(i + tonic) % 12] - mean_a, b = profile[i] - mean_b;
			ab += a * b; aa += a * a; bb += b * b;
		}
		return aa > 0 ? ab / std::sqrt(aa * bb) : 0.0;
	};
	double best[2] = { -2, -2 };
	int tonic[2] = { 0, 0 };
	for (int t = 0; t < 12; t++) {
		double major = correlate(kMajor, t), minor = correlate(kMinor, t);
		if (major > best[0]) { best[0] = major; tonic[0] = t; }
		if (minor > best[1]) { best[1] = minor; tonic[1] = t; }
	}
	key.minor = best[1] > best[0];
	key.tonic = tonic[key.minor ? 1 : 0];
	key.score = best[key.minor ? 1 : 0];
	key.margin = std::abs(best[0] - best[1]);
	return key;
}

json analyze(const Features& features, double offset) {
	std::vector<float> onset;
	Beat beat = find_beat(features, onset);
	json result = { {"duration", round_to(features.duration, 0.01)} };
	const int n = (int)features.flux.size();

	// 音が鳴っている範囲
	float loudest = *std::max_element(features.rms.begin(), features.rms.end());
	int first_sound = 0, last_sound = n - 1;
	while (first_sound < n - 1 && features.rms[first_sound] < loudest * 0.02f) first_sound++;
	while (last_sound > 0 && features.rms[last_sound] < loudest * 0.02f) last_sound--;
	result["music_start"] = round_to(offset + (first_sound > 2 ? features.time_of(first_sound) : 0.0), 0.01);
	result["music_end"] = round_to(offset + (std::min)(features.duration, features.time_of(last_sound + 1)), 0.01);
	if (beat.period <= 0) {
		result["note"] = "拍を見つけられませんでした (無音に近いか、リズムの無い音です)。";
		return result;
	}

	const double interval = beat.period * kHop / features.rate;
	const double first_beat = features.time_of(beat.phase);
	std::vector<double> beats;	// 拍の位置 (コマ)
	for (double position = beat.phase; position < n - 1; position += beat.period) beats.push_back(position);

	// 小節の頭 (4拍子と仮定して、低音の立ち上がりが一番強く揃う拍)
	double low_sum[4] = {};
	std::vector<double> strength(beats.size());
	for (size_t k = 0; k < beats.size(); k++) {
		double low = 0, hit = 0;
		for (int d = -1; d <= 1; d++) {
			low = (std::max)(low, interpolate(features.low_flux, beats[k] + d));
			hit = (std::max)(hit, interpolate(onset, beats[k] + d));
		}
		low_sum[k % 4] += low;
		strength[k] = hit;
	}
	int downbeat = (int)(std::max_element(low_sum, low_sum + 4) - low_sum);

	result["bpm"] = round_to(60.0 / interval, 0.01);
	result["beat_interval"] = round_to(interval, 0.0001);
	result["first_beat"] = round_to(offset + first_beat, 0.001);
	result["bar_start"] = round_to(offset + first_beat + downbeat * interval, 0.001);
	result["beats"] = (int)beats.size();
	result["beat_confidence"] = beat.confidence >= 2.2 ? "high" : beat.confidence >= 1.5 ? "medium" : "low";

	// 小節ごとの音量から、静かな所・盛り上がる所を区切る
	struct Bar { double start, end, level; int label; };
	std::vector<Bar> bars;
	auto level_between = [&](double a, double b) {
		int from = (std::max)(0, (int)a), to = (std::min)(n, (int)b);
		double total = 0;
		for (int i = from; i < to; i++) total += (double)features.rms[i] * features.rms[i];
		return to > from ? 10.0 * std::log10(total / (to - from) + 1e-12) : -120.0;
	};
	double bar_frames = beat.period * 4, bar_origin = beat.phase + downbeat * beat.period;
	while (bar_origin - bar_frames > -bar_frames * 0.5) bar_origin -= bar_frames;
	for (double position = bar_origin; position < n - 1; position += bar_frames) {
		double a = (std::max)(0.0, position), b = (std::min)((double)n - 1, position + bar_frames);
		if (b - a < bar_frames * 0.25) continue;
		bars.push_back({ a, b, level_between(a, b), 1 });
	}
	if (!bars.empty()) {
		std::vector<double> levels;
		for (const Bar& bar : bars) levels.push_back(bar.level);
		double reference = percentile(levels, 0.9);
		for (Bar& bar : bars) {
			bar.level -= reference;
			bar.label = bar.level >= -2.5 ? 2 : bar.level <= -9.0 ? 0 : 1;
		}
		// 1小節だけ違う所はならす
		for (size_t i = 1; i + 1 < bars.size(); i++) {
			if (bars[i - 1].label == bars[i + 1].label && bars[i].label != bars[i - 1].label) bars[i].label = bars[i - 1].label;
		}
		static const char* kNames[] = { "low", "mid", "high" };
		json sections = json::array();
		json accents = json::array();
		struct Span { int from, to, label; };
		std::vector<Span> spans;
		size_t begin = 0;
		for (size_t i = 1; i <= bars.size(); i++) {
			if (i < bars.size() && bars[i].label == bars[begin].label) continue;
			double total = 0;
			for (size_t k = begin; k < i; k++) total += bars[k].level;
			double start = begin == 0 ? 0.0 : features.time_of(bars[begin].start), end = i == bars.size() ? features.duration : features.time_of(bars[i].start);
			spans.push_back({ begin == 0 ? 0 : (int)bars[begin].start, i == bars.size() ? n : (int)bars[i].start, bars[begin].label });
			sections.push_back({ {"start", round_to(offset + start, 0.01)}, {"end", round_to(offset + end, 0.01)}, {"energy", kNames[bars[begin].label]},
				{"bars", (int)(i - begin)}, {"level_db", round_to(total / (i - begin), 0.1)} });
			// 盛り上がりに入る瞬間は、見せ場の切り替えに向く
			if (begin > 0 && bars[begin].label > bars[begin - 1].label) accents.push_back({ {"time", round_to(offset + start, 0.001)}, {"kind", "rise"} });
			begin = i;
		}
		// 区間ごとの役割と、合いそうな切り替えの細かさ。全体の曲調
		std::vector<int> peaks(n + 1, 0);	// 音の立ち上がりの数 (累計)
		{
			double mean = 0;
			for (int i = 0; i < n; i++) mean += onset[i];
			mean /= n;
			for (int i = 0; i < n; i++) {
				bool peak = i > 0 && i + 1 < n && onset[i] > mean * 1.5 && onset[i] >= onset[i - 1] && onset[i] > onset[i + 1];
				peaks[i + 1] = peaks[i] + (peak ? 1 : 0);
			}
		}
		auto centroid_between = [&](int from, int to) {
			double weighted = 0, total = 0;
			for (int i = (std::max)(0, from); i < (std::min)(n, to); i++) { weighted += (double)features.centroid[i] * features.rms[i]; total += features.rms[i]; }
			return total > 0 ? weighted / total : 0.0;
		};
		const double fps = features.frames_per_second();
		double high_time = 0, low_time = 0;
		// 盛り上がる区間が3つ以上ある時は、その中で一番大きく鳴る所だけを climax にして、残りは main にする
		int high_count = 0;
		double top_level = -1e9;
		for (size_t i = 0; i < spans.size(); i++) {
			if (spans[i].label != 2 || spans[i].to - spans[i].from < bar_frames * 2) continue;
			high_count++;
			top_level = (std::max)(top_level, sections[i]["level_db"].get<double>());
		}
		for (size_t i = 0; i < spans.size(); i++) {
			const Span& span = spans[i];
			const bool first = i == 0, last = i + 1 == spans.size();
			const char* role = "verse";
			if (spans.size() == 1) role = span.label == 2 ? "climax" : "verse";
			else if (first && span.label < 2) role = "intro";
			else if (last && span.label < 2) role = "outro";
			else if (span.label == 2) role = high_count >= 3 && sections[i]["level_db"].get<double>() < top_level - 0.4 ? "main" : "climax";
			else if (span.label == 0) role = "break";
			else if (!last && spans[i + 1].label == 2) role = "build";
			double target = !strcmp(role, "climax") ? 1.2 : !strcmp(role, "main") ? 1.7 : !strcmp(role, "build") ? 2.2 : !strcmp(role, "verse") ? 3.0 : !strcmp(role, "intro") ? 4.0 : 4.5;
			double every = 1, best_distance = 1e9;
			for (double candidate : { 1.0, 2.0, 4.0, 8.0, 16.0 }) {
				double distance = std::abs(std::log(candidate * interval / target));
				if (distance < best_distance) { best_distance = distance; every = candidate; }
			}
			double seconds = (span.to - span.from) / fps;
			double sounding_seconds = (std::max)(0, (std::min)(span.to, last_sound + 1) - (std::max)(span.from, first_sound)) / fps;
			if (span.label == 2) high_time += sounding_seconds;
			if (span.label == 0) low_time += sounding_seconds;
			sections[i]["role"] = role;
			sections[i]["cut_every_beats"] = every;
			sections[i]["cut_seconds"] = round_to(every * interval, 0.01);
			sections[i]["onsets_per_second"] = round_to(seconds > 0 ? (peaks[(std::min)(n, span.to)] - peaks[(std::max)(0, span.from)]) / seconds : 0.0, 0.1);
			sections[i]["brightness_hz"] = round_to(centroid_between(span.from, span.to), 10);
		}
		result["sections"] = sections;
		{
			static const char* kTones[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
			const double bpm = 60.0 / interval;
			const double sounding = (std::max)(1.0, (last_sound - first_sound) / fps);
			const double onset_rate = (peaks[last_sound + 1] - peaks[first_sound]) / sounding;
			const double centroid = centroid_between(first_sound, last_sound + 1);
			std::vector<double> levels;
			for (const Bar& bar : bars) levels.push_back(bar.level);
			const double range = percentile(levels, 0.9) - percentile(levels, 0.1);
			Key key = find_key(features, first_sound, last_sound + 1);
			json mood = {
				{"tempo_feel", bpm < 85 ? "slow" : bpm < 115 ? "medium" : bpm < 150 ? "fast" : "very_fast"},
				{"intensity", onset_rate >= 4.0 || (onset_rate >= 3.2 && bpm >= 140 && high_time / sounding >= 0.5) ? "intense" : onset_rate >= 2.2 ? "moderate" : "calm"},
				{"onsets_per_second", round_to(onset_rate, 0.1)},
				{"brightness", centroid >= 2600 ? "bright" : centroid >= 1500 ? "neutral" : "dark"},
				{"brightness_hz", round_to(centroid, 10)},
				{"dynamics", range >= 8 ? "dramatic" : range >= 4 ? "varied" : "flat"},
				{"level_range_db", round_to(range, 0.1)},
				{"loud_share", round_to(high_time / sounding, 0.01)},
				{"quiet_share", round_to(low_time / sounding, 0.01)},
			};
			if (key.tonic >= 0) {
				mood["key"] = std::string(kTones[key.tonic]) + (key.minor ? " minor" : " major");
				mood["mode"] = key.minor ? "minor" : "major";
				mood["mode_confidence"] = key.score < 0.45 ? "low" : key.margin >= 0.08 ? "high" : key.margin >= 0.03 ? "medium" : "low";
			}
			mood["note"] = "音の特徴からの推定です。mode (長調・短調) は外れることがあり、mode_confidence が low の時は当てにしません。ユーザーが曲の雰囲気を言葉で伝えている時は、そちらを優先します。";
			result["mood"] = mood;
		}

		// 特に強く鳴る拍 (フラッシュや揺れを合わせる候補)
		std::vector<double> sorted = strength;
		double median = percentile(sorted, 0.5);
		std::vector<size_t> order(beats.size());
		for (size_t k = 0; k < order.size(); k++) order[k] = k;
		std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return strength[a] > strength[b]; });
		std::vector<size_t> chosen;
		for (size_t k : order) {
			if (chosen.size() >= 12 || strength[k] < median * 2.5 || median <= 0) break;
			bool near_other = false;
			for (size_t other : chosen) if (std::abs((long long)other - (long long)k) < 8) near_other = true;
			if (!near_other) chosen.push_back(k);
		}
		std::sort(chosen.begin(), chosen.end());
		for (size_t k : chosen) accents.push_back({ {"time", round_to(offset + features.time_of(beats[k]), 0.001)}, {"kind", "hit"} });
		std::sort(accents.begin(), accents.end(), [](const json& a, const json& b) { return a["time"].get<double>() < b["time"].get<double>(); });
		result["accents"] = accents;
	}
	std::string note = "拍の時間は first_beat + n × beat_interval です。bar_start は小節の頭の推定 (4拍子と仮定) で、外れることがあります。";
	if (beat.confidence < 1.5) note += " 拍がはっきりしない曲なので、テンポの推定は当てにならない可能性があります。";
	note += " 体感より速すぎる・遅すぎる時は、拍の数え方 (every_beats) を倍や半分にして合わせてください。";
	result["note"] = note;
	return result;
}

// 文字コードを判定して UTF-8 にする (UTF-8 / UTF-16 / Shift_JIS)
std::string decode_text(const std::string& bytes) {
	if (bytes.size() >= 2 && (unsigned char)bytes[0] == 0xFF && (unsigned char)bytes[1] == 0xFE) {
		return to_utf8((const wchar_t*)(bytes.data() + 2), (int)((bytes.size() - 2) / 2));
	}
	if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xEF && (unsigned char)bytes[1] == 0xBB && (unsigned char)bytes[2] == 0xBF) return bytes.substr(3);
	if (bytes.empty()) return {};
	if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), (int)bytes.size(), nullptr, 0) > 0) return bytes;
	int length = MultiByteToWideChar(932, 0, bytes.data(), (int)bytes.size(), nullptr, 0);
	std::wstring wide(length, L'\0');
	MultiByteToWideChar(932, 0, bytes.data(), (int)bytes.size(), wide.data(), length);
	return to_utf8(wide);
}

// "01:02:03,450" "02:03.45" "83.2" のような時間を秒にする。読めなければ -1
double parse_time(std::string text) {
	std::replace(text.begin(), text.end(), ',', '.');
	double parts[3] = {};
	int count = 0;
	size_t at = 0;
	while (count < 3) {
		size_t colon = text.find(':', at);
		std::string piece = text.substr(at, colon == std::string::npos ? std::string::npos : colon - at);
		if (piece.empty() || piece.find_first_not_of("0123456789. ") != std::string::npos) return -1;
		parts[count++] = atof(piece.c_str());
		if (colon == std::string::npos) break;
		at = colon + 1;
	}
	if (count == 3) return parts[0] * 3600 + parts[1] * 60 + parts[2];
	if (count == 2) return parts[0] * 60 + parts[1];
	return count == 1 ? parts[0] : -1;
}

std::string trim(const std::string& text) {
	size_t a = text.find_first_not_of(" \t\r\n"), b = text.find_last_not_of(" \t\r\n");
	return a == std::string::npos ? std::string() : text.substr(a, b - a + 1);
}

}

json tool_analyze_music(const json& input, const std::atomic<bool>& cancelled) {
	if (!input.contains("file") || !input["file"].is_string()) return error("file (音声か動画のファイルのフルパス) を指定してください。");
	std::wstring file = to_wide(input["file"].get<std::string>());
	if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) return error("ファイルが存在しません。");
	double from = input.contains("start") && input["start"].is_number() ? (std::max)(0.0, input["start"].get<double>()) : 0.0;
	double to = input.contains("end") && input["end"].is_number() ? input["end"].get<double>() : 1e9;
	if (to <= from) return error("end は start より後にしてください。");
	double timeline_start = input.contains("timeline_start") && input["timeline_start"].is_number() ? input["timeline_start"].get<double>() : 0.0;

	MediaSession session;
	Features features;
	std::string message;
	if (!extract_features(file, from, to, cancelled, features, message)) return error(message);
	// 返す時間は、タイムライン上の時間に直す (音声の from 秒目が、タイムラインの timeline_start 秒に置かれている)
	json result = analyze(features, timeline_start);
	// 同じフォルダにある、同じ名前の歌詞・字幕ファイル
	{
		size_t slash = file.find_last_of(L"\\/"), dot = file.find_last_of(L'.');
		std::wstring base = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? file.substr(0, dot) : file;
		for (const wchar_t* extension : { L".lrc", L".srt", L".vtt", L".txt" }) {
			std::wstring candidate = base + extension;
			DWORD attributes = GetFileAttributesW(candidate.c_str());
			if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
			result["lyrics_file"] = to_utf8(candidate);
			break;
		}
		if (!result.contains("lyrics_file")) result["lyrics_hint"] = "BGM と同じフォルダに、同じ名前の歌詞ファイル (.lrc / .srt / .vtt / .txt) はありませんでした。";
	}
	if (from > 0 || timeline_start != 0) result["time_base"] = "返した時間はタイムライン上の時間です (音声の " + std::to_string(from).substr(0, 6) + " 秒目がタイムラインの " + std::to_string(timeline_start).substr(0, 6) + " 秒)。";
	if (features.duration >= kMaxSeconds - 1) result["truncated"] = "長い音声なので、先頭の20分だけを解析しました。";
	return result;
}

json tool_read_lyrics(const json& input) {
	if (!input.contains("file") || !input["file"].is_string()) return error("file (歌詞・字幕ファイルのフルパス。.srt / .lrc / .vtt / .txt) を指定してください。");
	std::wstring file = to_wide(input["file"].get<std::string>());
	std::ifstream stream(file, std::ios::binary);
	if (!stream) return error("ファイルを開けません。");
	std::ostringstream buffer;
	buffer << stream.rdbuf();
	std::string bytes = buffer.str();
	if (bytes.size() > 2 * 1024 * 1024) return error("ファイルが大きすぎます (2MBまで)。");
	std::string text = decode_text(bytes);
	double offset = input.contains("timeline_start") && input["timeline_start"].is_number() ? input["timeline_start"].get<double>() : 0.0;

	struct Line { double start = -1, end = -1; std::string text; int verse = 0; };
	std::vector<Line> lines;
	std::vector<std::string> rows;
	{
		std::istringstream reader(text);
		for (std::string row; std::getline(reader, row);) rows.push_back(trim(row));
	}
	bool timed = false;
	int verse = 1;
	for (size_t i = 0; i < rows.size(); i++) {
		const std::string& row = rows[i];
		if (row.empty()) {
			if (!lines.empty() && lines.back().verse == verse) verse++;
			continue;
		}
		size_t arrow = row.find("-->");
		if (arrow != std::string::npos) {
			// SRT / WebVTT: 「開始 --> 終了」の次の行から空行までが文
			double start = parse_time(trim(row.substr(0, arrow)));
			std::string rest = trim(row.substr(arrow + 3));
			double end = parse_time(rest.substr(0, rest.find(' ')));
			Line line{ start, end, "" };
			for (i++; i < rows.size() && !rows[i].empty(); i++) line.text += (line.text.empty() ? "" : " ") + rows[i];
			if (start >= 0 && !line.text.empty()) { lines.push_back(line); timed = true; }
			continue;
		}
		if (row[0] == '[') {
			// LRC: [mm:ss.xx]歌詞 (同じ行に時間が複数付くこともある)
			std::vector<double> times;
			size_t at = 0;
			while (at < row.size() && row[at] == '[') {
				size_t close = row.find(']', at);
				if (close == std::string::npos) break;
				double time = parse_time(row.substr(at + 1, close - at - 1));
				if (time >= 0 && row.substr(at + 1, close - at - 1).find(':') != std::string::npos) times.push_back(time);
				at = close + 1;
			}
			std::string words = trim(row.substr(at));
			if (!times.empty()) {
				timed = true;
				if (!words.empty()) for (double time : times) lines.push_back({ time, -1, words });
				continue;
			}
			if (at > 0 && words.empty()) continue;	// [ar:歌手] のような情報の行
		}
		// 番号だけの行 (SRTの通し番号) と WebVTT の見出しは飛ばす
		if (row.find_first_not_of("0123456789") == std::string::npos || row == "WEBVTT") continue;
		lines.push_back({ -1, -1, row, verse });
	}
	if (timed) {
		lines.erase(std::remove_if(lines.begin(), lines.end(), [](const Line& line) { return line.start < 0; }), lines.end());
		std::stable_sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) { return a.start < b.start; });
		// 終わりの時間が無い行は、次の行の始まりまで (長くても8秒)
		for (size_t i = 0; i < lines.size(); i++) {
			if (lines[i].end >= 0) continue;
			lines[i].end = i + 1 < lines.size() ? (std::min)(lines[i + 1].start, lines[i].start + 8.0) : lines[i].start + 4.0;
		}
	}
	json list = json::array();
	const size_t limit = 400;
	for (size_t i = 0; i < lines.size() && i < limit; i++) {
		json entry = { {"text", lines[i].text} };
		if (timed) {
			entry["start"] = round_to(lines[i].start + offset, 0.01);
			entry["end"] = round_to(lines[i].end + offset, 0.01);
		} else {
			entry["verse"] = lines[i].verse;
		}
		list.push_back(std::move(entry));
	}
	json result = { {"timed", timed}, {"count", (int)lines.size()}, {"lines", list} };
	if (lines.size() > limit) result["note"] = "行が多い為、先頭の400行だけを返しました。";
	else if (lines.empty()) result["note"] = "歌詞・セリフの行が見つかりませんでした。";
	else if (!timed) result["note"] = "時間の情報が無いファイルです。どの行がいつ歌われるかは分かりません。verse は空行で区切られたまとまりの番号で、曲の区間 (analyze_music の sections) に順に割り当てる時の手掛かりになります。正確に合わせるには、時間付きの歌詞 (.lrc / .srt) か、タイムライン上のテロップが必要です。";
	return result;
}

}
