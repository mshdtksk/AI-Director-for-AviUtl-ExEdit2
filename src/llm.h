// Claude API (Messages API) との通信と、ツール呼び出しのループ
#pragma once
#include <windows.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

struct LlmConfig {
	std::string provider = "anthropic";	// "anthropic" (Claude API) / "aws" (Claude Platform on AWS)
	std::string workspace_id;	// Claude Platform on AWS のワークスペースID (anthropic-workspace-id ヘッダー)
	std::string api_key;		// APIキー (Claude APIは x-api-key、AWSは Authorization: Bearer で送る)
	std::string auth_token;		// APIキーが無い場合に Authorization: Bearer で送るトークン
	std::string key_source;		// 認証情報の入手元 (エラー表示用)
	std::string base_url = "https://api.anthropic.com";
	std::string model = "claude-opus-5-5";
	std::string effort = "medium";
	bool fallbacks = true;		// 安全分類器に断られた場合のサーバー側フォールバック
};

class Agent {
public:
	// ツールを実行して結果を返す (ワーカースレッドから呼ばれる)
	std::function<json(const std::string& name, const json& input)> run_tool;
	// 進捗の表示 (ワーカースレッドから呼ばれる)
	std::function<void(const std::string& text)> log;

	// messagesの末尾にユーザーの依頼が入った状態で呼ぶ。AIが作業を終えるまでツール呼び出しを繰り返す。
	// 成功時はtrueを返し、messagesに経過が追記される。
	// 失敗・中止時はfalseを返し、error_messageに理由が入る (messagesは呼び出し前の状態に戻す)。
	bool run(const LlmConfig& config, const std::string& system_prompt, const json& tools, json& messages, std::string& error_message);

	// 実行中の通信を中断させる (別スレッドから呼べる)
	void cancel();
	void reset_cancel() { cancelled_ = false; }
	bool cancelled() const { return cancelled_; }

private:
	struct HttpResult {
		bool sent = false;			// HTTPの応答を受け取れたか
		DWORD status = 0;
		std::string body;
		std::string retry_after;
		std::string error;			// 通信自体の失敗理由
	};
	HttpResult post(const LlmConfig& config, const std::string& body);
	bool wait(DWORD milliseconds);

	std::atomic<bool> cancelled_{ false };
	std::mutex handle_mutex_;
	void* request_handle_ = nullptr;	// 実行中のHINTERNET (中断用)
};
