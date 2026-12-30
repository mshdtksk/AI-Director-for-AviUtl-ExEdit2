// Claude API (Messages API) との通信と、ツール呼び出しのループ
//
// C++には公式SDKが無い為、WinHTTPで直接 POST /v1/messages を呼び出している。
#include <windows.h>
#include <winhttp.h>
#include <string>
#include <vector>

#include "llm.h"
#include "util.h"

namespace {

const int kMaxTurns = 150;			// 1回の依頼でAPIを呼ぶ回数の上限 (暴走防止)
const int kMaxTokens = 16000;
const int kMaxRetries = 3;

std::string last_error_text(const char* where) {
	DWORD code = GetLastError();
	return std::string(where) + " に失敗しました (WinHTTPエラー " + std::to_string(code) + ")";
}

// 認証・権限エラーの時に、キーの中身を出さずに原因の見当が付く情報を作る
std::string describe_credential(const LlmConfig& config, DWORD status, const std::string& message) {
	const std::string& key = config.api_key.empty() ? config.auth_token : config.api_key;
	std::string text = "\n使用した認証情報: " + config.key_source + " / 先頭 \"" + key.substr(0, 7) + "…\" / " + std::to_string(key.size()) + "文字";
	if (config.provider == "aws") {
		if (message.find("web identity federation") != std::string::npos) {
			return text + "\nAWSアカウントで外部向けWeb ID連携が無効です。AWS CLIで aws iam enable-outbound-web-identity-federation を1回実行してください。";
		}
		if (key.rfind("sk-ant-", 0) == 0) {
			return text + "\nこれは Claude Console (platform.claude.com) のキーです。Claude Platform on AWS では、AWSコンソールの「Claude Platform on AWS → API keys」で発行したキーを使います。Claude Console のキーを使う場合は「設定」の接続先を「Claude API (Anthropic)」にしてください。";
		}
		if (status == 403) {
			return text + "\nワークスペースIDが違うか、キーを発行したIAMユーザー/ロールに権限が足りません。ワークスペースIDとリージョンが正しいか、IAMポリシーに aws-external-anthropic:CallWithBearerToken と sts:GetWebIdentityToken / sts:TagGetWebIdentityToken があるかを確認してください。";
		}
		return text + "\nキーが無効か期限切れです (短期キーは最長12時間)。AWSコンソールの「Claude Platform on AWS → API keys」で発行し直し、リージョンがワークスペースのリージョンと同じかも確認してください。";
	}
	if (key.rfind("sk-ant-oat", 0) == 0) {
		text += "\nこれはClaudeのサブスクリプション用のトークンで、APIキーではありません。Claude Console (platform.claude.com) の「API keys」で発行した sk-ant-api… で始まるキーを設定してください。";
	} else if (key.rfind("sk-ant-admin", 0) == 0) {
		text += "\nこれは管理用のAdminキーです。通常のAPIキー (sk-ant-api… で始まるもの) を設定してください。";
	} else if (key.rfind("sk-ant-", 0) != 0) {
		text += "\nClaude Console のAPIキーは sk-ant-api… で始まります。AWSコンソールで発行したキーを使う場合は「設定」の接続先を「Claude Platform on AWS」に切り替えてください。";
	} else {
		text += "\nキーの形式は正しいので、キーが無効化・削除されているか、コピー時に一部が欠けた可能性があります。Claude Console で新しいキーを発行して「設定」に貼り直してください。";
	}
	return text;
}

std::wstring query_header(HINTERNET request, const wchar_t* name) {
	wchar_t buffer[256];
	DWORD size = sizeof(buffer);
	if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, name, buffer, &size, WINHTTP_NO_HEADER_INDEX)) {
		return std::wstring(buffer, size / sizeof(wchar_t));
	}
	return {};
}

// ログ表示用にツール入力を短くまとめる
std::string summarize_tool_input(const std::string& name, const json& input) {
	if (name == "edit_timeline" && input.contains("operations") && input["operations"].is_array()) {
		std::string text;
		int count = 0;
		for (const auto& operation : input["operations"]) {
			if (count++ >= 6) {
				text += " …他" + std::to_string(input["operations"].size() - 6) + "件";
				break;
			}
			if (!text.empty()) text += ", ";
			text += operation.is_object() ? operation.value("op", "?") : std::string("?");
			if (operation.is_object()) {
				if (operation.contains("effect") && operation["effect"].is_string()) text += "(" + operation["effect"].get<std::string>() + ")";
				else if (operation.contains("media_file") && operation["media_file"].is_string()) text += "(素材)";
			}
		}
		return text;
	}
	if (name == "place_materials" && input.contains("items") && input["items"].is_array()) {
		return "素材 " + std::to_string(input["items"].size()) + " 件を配置";
	}
	if (name == "snap_cuts_to_beats") return "場面の切り替えを拍へ寄せる";
	if (name == "retime_scenes") return input.value("dry_run", false) ? "場面の組み直しを試算" : "場面を曲の構成に合わせて組み直す";
	if (name == "analyze_music") return "BGM の拍と盛り上がりを解析";
	if (name == "apply_to_objects") {
		std::string text = "条件に合うオブジェクトにまとめて適用";
		if (input.contains("add_effects") && input["add_effects"].is_array()) {
			for (const auto& entry : input["add_effects"]) if (entry.is_object() && entry.contains("effect") && entry["effect"].is_string()) text += " +" + entry["effect"].get<std::string>();
		}
		if (input.contains("ease") && input["ease"].is_string()) text += " 緩急=" + input["ease"].get<std::string>();
		if (input.contains("flash")) text += " フラッシュ";
		return text;
	}
	if (name == "create_cut_slots" && input.contains("cuts") && input["cuts"].is_array()) {
		return "場面の枠 " + std::to_string(input["cuts"].size() > 0 ? input["cuts"].size() - 1 : 0) + " 個を作成";
	}
	std::string text = input.dump();
	if (text.size() > 160) text = to_utf8(to_wide(text).substr(0, 80)) + "…";
	return text == "{}" ? std::string() : text;
}

}

void Agent::cancel() {
	cancelled_ = true;
	std::lock_guard<std::mutex> lock(handle_mutex_);
	if (request_handle_) {
		// 同期呼び出し中のハンドルを閉じると、待機中の送受信がエラーで戻る
		WinHttpCloseHandle((HINTERNET)request_handle_);
		request_handle_ = nullptr;
	}
}

bool Agent::wait(DWORD milliseconds) {
	for (DWORD elapsed = 0; elapsed < milliseconds; elapsed += 100) {
		if (cancelled_) return false;
		Sleep(100);
	}
	return !cancelled_;
}

Agent::HttpResult Agent::post(const LlmConfig& config, const std::string& body) {
	HttpResult result;

	std::wstring url = to_wide(config.base_url);
	while (!url.empty() && url.back() == L'/') url.pop_back();
	url += L"/v1/messages";
	URL_COMPONENTS parts{};
	parts.dwStructSize = sizeof(parts);
	wchar_t host[256], path[1024];
	parts.lpszHostName = host;
	parts.dwHostNameLength = 256;
	parts.lpszUrlPath = path;
	parts.dwUrlPathLength = 1024;
	if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) {
		result.error = "接続先URLが不正です: " + to_utf8(url);
		return result;
	}

	HINTERNET session = WinHttpOpen(L"AviUtl2-AIDirector/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!session) {
		result.error = last_error_text("通信の初期化");
		return result;
	}
	// 考える時間が長いことがあるので受信の待ち時間を長めにする
	WinHttpSetTimeouts(session, 15000, 30000, 60000, 600000);
	HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
	HINTERNET request = connect
		? WinHttpOpenRequest(connect, L"POST", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
			parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
		: nullptr;
	if (!request) {
		result.error = last_error_text("接続");
		if (connect) WinHttpCloseHandle(connect);
		WinHttpCloseHandle(session);
		return result;
	}
	{
		std::lock_guard<std::mutex> lock(handle_mutex_);
		request_handle_ = request;
	}

	std::wstring headers = L"Content-Type: application/json\r\nanthropic-version: 2026-10-21\r\n";
	if (config.fallbacks) headers += L"anthropic-beta: server-side-fallback-2026-07-01\r\n";
	if (config.provider == "aws") {
		// Claude Platform on AWS : APIキーはBearerで送り、対象のワークスペースをヘッダーで指定する
		headers += L"Authorization: Bearer " + to_wide(config.api_key) + L"\r\n";
		headers += L"anthropic-workspace-id: " + to_wide(config.workspace_id) + L"\r\n";
	} else if (!config.api_key.empty()) {
		headers += L"x-api-key: " + to_wide(config.api_key) + L"\r\n";
	} else {
		headers += L"Authorization: Bearer " + to_wide(config.auth_token) + L"\r\n";
	}

	bool ok = !cancelled_
		&& WinHttpSendRequest(request, headers.c_str(), (DWORD)headers.size(), (LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0)
		&& WinHttpReceiveResponse(request, nullptr);
	if (ok) {
		DWORD status = 0, size = sizeof(status);
		WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
		result.status = status;
		result.retry_after = to_utf8(query_header(request, L"retry-after"));
		for (;;) {
			DWORD available = 0;
			if (!WinHttpQueryDataAvailable(request, &available)) {
				ok = false;
				break;
			}
			if (available == 0) break;
			std::string chunk(available, '\0');
			DWORD read = 0;
			if (!WinHttpReadData(request, chunk.data(), available, &read)) {
				ok = false;
				break;
			}
			result.body.append(chunk.data(), read);
		}
	}
	if (!ok) {
		result.error = cancelled_ ? "中止しました" : last_error_text("APIとの通信");
	} else {
		result.sent = true;
	}

	{
		// cancel()が先に閉じていた場合は二重に閉じない
		std::lock_guard<std::mutex> lock(handle_mutex_);
		if (request_handle_) {
			WinHttpCloseHandle(request);
			request_handle_ = nullptr;
		}
	}
	WinHttpCloseHandle(connect);
	WinHttpCloseHandle(session);
	return result;
}

// from 番目以降のアシスタントのメッセージから思考ブロックを外す
static void strip_thinking(json& messages, size_t from) {
	for (size_t i = from; i < messages.size(); i++) {
		json& message = messages[i];
		if (message.value("role", "") != "assistant" || !message["content"].is_array()) continue;
		json kept = json::array();
		for (auto& part : message["content"]) {
			std::string type = part.value("type", "");
			if (type != "thinking" && type != "redacted_thinking") kept.push_back(part);
		}
		if (kept.size() == message["content"].size()) continue;
		if (kept.empty()) kept.push_back({ {"type", "text"}, {"text", "(省略)"} });
		message["content"] = kept;
	}
}

// 画像付きのツール結果が kPruneAt 件を超えたら、新しい kKeepImageMessages 件以外の画像を説明文に置き換える
static void prune_old_images(json& messages) {
	const int kKeepImageMessages = 4;
	const int kPruneAt = 12;
	auto has_image = [](const json& message) {
		if (message.value("role", "") != "user" || !message.contains("content") || !message["content"].is_array()) return false;
		for (auto& part : message["content"]) {
			if (part.value("type", "") != "tool_result" || !part.contains("content") || !part["content"].is_array()) continue;
			for (auto& inner : part["content"]) if (inner.value("type", "") == "image") return true;
		}
		return false;
	};
	int total = 0;
	for (size_t i = 0; i < messages.size(); i++) if (has_image(messages[i])) total++;
	if (total <= kPruneAt) return;
	int with_images = 0;
	size_t first_changed = messages.size();
	for (size_t i = messages.size(); i-- > 0;) {
		json& message = messages[i];
		if (!has_image(message) || ++with_images <= kKeepImageMessages) continue;
		for (auto& part : message["content"]) {
			if (part.value("type", "") != "tool_result" || !part.contains("content") || !part["content"].is_array()) continue;
			for (auto& inner : part["content"]) {
				if (inner.value("type", "") == "image") inner = { {"type", "text"}, {"text", "(この画像は前に確認済みの為、省略しました。もう一度見る必要がある時は、同じツールを呼び直してください)"} };
			}
		}
		first_changed = i;
	}
	strip_thinking(messages, first_changed);
}

bool Agent::run(const LlmConfig& config, const std::string& system_prompt, const json& tools, json& messages, std::string& error_message) {
	const size_t initial_size = messages.size();
	auto fail = [&](const std::string& message) {
		// 途中で止まるとツール呼び出しと結果の対応が崩れるので、依頼前の状態に戻す
		while (messages.size() > initial_size) messages.erase(messages.size() - 1);
		if (messages.size() > 0) messages.erase(messages.size() - 1);
		error_message = message;
		return false;
	};

	int truncations = 0;
	for (int turn = 0; turn < kMaxTurns; turn++) {
		// 画像は会話に積み上がるとリクエストが大きくなり過ぎるので、古いものを省く。
		// 思考ブロックの署名は「それより前の会話の内容」に結び付いていて、前のメッセージを書き換えると
		// 後ろの思考ブロックがAPIに拒否される (HTTP 400)。そこで省くのは溜まってからまとめて行い、
		// 書き換えた位置より後ろの思考ブロックは一緒に外す。
		prune_old_images(messages);
		auto build_payload = [&]() {
			json body = {
				{"model", config.model},
				{"max_tokens", kMaxTokens},
				{"system", system_prompt},
				{"tools", tools},
				{"messages", messages},
				// 毎回同じ先頭部分(システムプロンプト・ツール定義・これまでの会話)をキャッシュして料金と待ち時間を減らす
				{"cache_control", {{"type", "ephemeral"}}},
			};
			if (!config.effort.empty()) body["output_config"] = { {"effort", config.effort} };
			if (config.fallbacks) body["fallbacks"] = "default";
			return body.dump(-1, ' ', false, json::error_handler_t::replace);
		};
		std::string payload = build_payload();
		bool thinking_reset = false;

		// 一時的な失敗 (混雑・レート制限・通信断) は少し待ってやり直す
		json response;
		for (int attempt = 0;; attempt++) {
			if (cancelled_) return fail("中止しました");
			HttpResult http = post(config, payload);
			if (cancelled_) return fail("中止しました");
			bool retryable = !http.sent || http.status == 408 || http.status == 409 || http.status == 429 || http.status >= 500;
			if (http.sent && http.status == 200) {
				response = json::parse(http.body, nullptr, false);
				if (response.is_discarded() || !response.is_object()) return fail("APIの応答を解釈出来ませんでした。");
				break;
			}
			std::string reason = http.error;
			if (http.sent) {
				json parsed = json::parse(http.body, nullptr, false);
				reason = "HTTP " + std::to_string(http.status);
				if (parsed.is_object() && parsed.contains("error") && parsed["error"].is_object()) {
					reason += " " + parsed["error"].value("type", "") + ": " + parsed["error"].value("message", "");
				}
				if (http.status == 401 || http.status == 403) {
					std::string message = parsed.is_object() ? parsed.dump(-1, ' ', false, json::error_handler_t::replace) : http.body;
					reason += describe_credential(config, http.status, message);
				}
			}
			if (http.sent && http.status == 400 && !thinking_reset && reason.find("thinking") != std::string::npos
				&& (reason.find("signature") != std::string::npos || reason.find("different conversation") != std::string::npos)) {
				// 会話の途中が書き換わっていて思考ブロックが無効になっている。思考ブロックを全て外して1度だけやり直す
				thinking_reset = true;
				strip_thinking(messages, 0);
				payload = build_payload();
				if (log) log("  ! 会話の記録を整え直して、やり直します。");
				attempt = -1;
				continue;
			}
			if (!retryable || attempt >= kMaxRetries) return fail("APIの呼び出しに失敗しました: " + reason);
			DWORD delay = 2000u << attempt;
			if (!http.retry_after.empty()) {
				int seconds = atoi(http.retry_after.c_str());
				if (seconds > 0 && seconds <= 120) delay = seconds * 1000;
			}
			if (log) log("一時的なエラーの為 " + std::to_string(delay / 1000) + " 秒後にやり直します (" + reason + ")");
			if (!wait(delay)) return fail("中止しました");
		}

		std::string stop_reason = response.value("stop_reason", "");
		json content = response.contains("content") && response["content"].is_array() ? response["content"] : json::array();

		// 文章はそのまま表示する
		for (const auto& block : content) {
			if (block.value("type", "") == "text" && log) {
				std::string text = block.value("text", "");
				if (!text.empty()) log(text);
			}
		}

		if (stop_reason == "refusal") {
			return fail("この依頼はAIの安全上の判断により処理されませんでした。内容を変えてお試しください。");
		}
		if (stop_reason == "max_tokens") {
			// 途中で切れた応答 (ツール呼び出し) は実行も履歴への追加もせず、小さく分けて出し直してもらう
			if (++truncations > 3 || messages.empty()) {
				return fail("AIの出力が長すぎて途中で切れました。依頼を小さく分けてお試しください (ここまでに行われた編集は残っています)。");
			}
			if (log) log("  ! AIの出力が長すぎて途中で切れた為、小さく分けてやり直します。");
			json& last = messages[messages.size() - 1];
			if (last["content"].is_string()) last["content"] = json::array({ { {"type", "text"}, {"text", last["content"].get<std::string>()} } });
			last["content"].push_back({ {"type", "text"}, {"text",
				"<system>直前のあなたの応答は、出力の長さの上限に達して途中で切れた為、破棄されました (ツールは実行されていません)。同じ内容を、1回のツール呼び出しを小さくして出し直してください。多くの枠に素材を入れる時は fill_empty_slots を使えば、枠を1個ずつ書かずに済みます。place_materials や edit_timeline は1回に40件程度までに分け、ファイルは folder を指定してファイル名だけで書いてください。</system>"} });
			continue;
		}

		// 応答はそのまま履歴に残す (思考ブロック等も次の呼び出しに必要)
		messages.push_back({ {"role", "assistant"}, {"content", content} });

		if (stop_reason == "pause_turn") continue;
		if (stop_reason != "tool_use") return true;

		// 要求されたツールを全て実行し、結果を1つのユーザーメッセージにまとめて返す
		json results = json::array();
		for (const auto& block : content) {
			if (block.value("type", "") != "tool_use") continue;
			std::string name = block.value("name", "");
			json input = block.contains("input") ? block["input"] : json::object();
			if (log) {
				std::string summary = summarize_tool_input(name, input);
				log("▶ " + name + (summary.empty() ? "" : " " + summary));
			}
			json output;
			if (cancelled_) {
				output = { {"error", "ユーザーが中止しました。"} };
			} else {
				output = run_tool ? run_tool(name, input) : json{ {"error", "ツールを実行出来ません。"} };
			}
			bool is_error = output.is_object() && output.contains("error");
			if (is_error && log) log("  ✕ " + output.value("error", ""));
			if (!is_error && output.is_object() && output.contains("note") && output["note"].is_string() && name == "edit_timeline" && log) {
				log("  ! 一部の操作が反映出来ませんでした。AIが原因を確認します。");
			}
			// 画像を返すツールは、説明の文章と画像を並べた内容にする
			json images = json::array();
			if (output.is_object() && output.contains("_images")) {
				images = output["_images"];
				output.erase("_images");
			}
			json result_content = output.dump(-1, ' ', false, json::error_handler_t::replace);
			if (!images.empty()) {
				result_content = json::array({ { {"type", "text"}, {"text", result_content.get<std::string>()} } });
				for (const auto& image : images) {
					result_content.push_back({ {"type", "text"}, {"text", image.value("label", "")} });
					result_content.push_back({ {"type", "image"}, {"source", { {"type", "base64"}, {"media_type", image.value("media_type", "image/jpeg")}, {"data", image.value("data", "")} }} });
				}
				if (log) log("  画像 " + std::to_string(images.size()) + " 枚をAIに渡しました");
			}
			json result = {
				{"type", "tool_result"},
				{"tool_use_id", block.value("id", "")},
				{"content", result_content},
			};
			if (is_error) result["is_error"] = true;
			results.push_back(std::move(result));
		}
		if (cancelled_) return fail("中止しました (中止前に行われた編集は「元に戻す」で取り消せます)");
		messages.push_back({ {"role", "user"}, {"content", results} });
	}
	return fail("やり取りの回数が上限に達した為、中断しました。");
}
