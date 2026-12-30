// 単体検証用の模擬APIサーバー (Messages APIの最小限の代役)
// 決まった順に応答を返しながら、プラグインが送る要求の形を検査する。
// usage: node mock_api.js <port>
const http = require("http");

const problems = [];
const check = (condition, what) => { if (!condition) problems.push(what); };
let step = 0;
let overloaded = false;
let truncatedAt = 0;

// 思考ブロックの署名は、作られた時点の「それより前の会話」に結び付く (本物のAPIと同じ検査の代役)
const bindings = {};
let signatures = 0;
let bindingErrors = 0;
function thinkingBlock(body) {
  const signature = "sig" + ++signatures;
  bindings[signature] = JSON.stringify(body.messages);
  return { type: "thinking", thinking: "", signature };
}
function brokenBinding(body) {
  for (let i = 0; i < body.messages.length; i++) {
    const message = body.messages[i];
    if (message.role !== "assistant" || !Array.isArray(message.content)) continue;
    for (let j = 0; j < message.content.length; j++) {
      const part = message.content[j];
      if (part.type === "thinking" && bindings[part.signature] !== JSON.stringify(body.messages.slice(0, i))) return "messages." + i + ".content." + j;
    }
  }
  return null;
}
const hasImage = (message) => message.role === "user" && Array.isArray(message.content)
  && message.content.some((part) => part.type === "tool_result" && Array.isArray(part.content) && part.content.some((inner) => inner.type === "image"));

// 追加の筋書き : 画像を何度も見る依頼 (古い画像の省略) と、途中が書き換わった会話からの復帰
function scenario(body) {
  let marker = -1;
  body.messages.forEach((message, i) => { if (message.role === "user" && typeof message.content === "string") marker = i; });
  const text = marker >= 0 ? body.messages[marker].content : "";
  if (text.includes("壊れた履歴")) {
    check(bindingErrors === 1, "broken history: rejected exactly once before recovery (got " + bindingErrors + ")");
    check(!body.messages.some((m) => m.role === "assistant" && m.content.some((p) => p.type === "thinking")), "broken history: thinking blocks removed on retry");
    return { stop_reason: "end_turn", content: [{ type: "text", text: "続けられます。" }] };
  }
  if (!text.includes("画像を何度も見る")) return null;
  check(bindingErrors === 0, "image loop: no thinking signature error while pruning images");
  const turns = body.messages.slice(marker).filter((m) => m.role === "assistant").length;
  const withImages = body.messages.filter(hasImage).length;
  check(withImages <= 12, "image loop: old images are pruned (" + withImages + " messages with images)");
  if (turns < 15) {
    return { stop_reason: "tool_use", content: [thinkingBlock(body),
      { type: "tool_use", id: "toolu_loop_" + turns, name: "view_reference_video", input: { file: "TEST", count: 2 } }] };
  }
  check(JSON.stringify(body.messages).includes("省略しました"), "image loop: placeholder left for pruned images");
  check(body.messages.some((m) => m.role === "assistant" && m.content.some((p) => p.type === "thinking")), "image loop: recent thinking blocks are kept");
  return { stop_reason: "end_turn", content: [thinkingBlock(body), { type: "text", text: "確認しました。" }] };
}

function reply(body, aws) {
  const extra = scenario(body);
  if (extra) return extra;
  step++;
  const last = body.messages[body.messages.length - 1];
  if (step === 1) {
    check(typeof body.system === "string" && body.system.includes("AviUtl"), "system prompt");
    check(!body.system.includes("__"), "system prompt has no unfilled placeholder");
    check(Array.isArray(body.tools) && body.tools.length === 23, "23 tools");
    check(body.model === "claude-opus-5-5" && body.max_tokens === 16000, "model / max_tokens");
    check(body.output_config && body.output_config.effort === "medium", "effort");
    check(aws ? body.fallbacks === undefined : body.fallbacks === "default", "fallbacks (sent only to the Claude API)");
    check(last.role === "user" && last.content.includes("<environment>") && last.content.includes("フェード"), "environment in first message");
    // 並列のツール呼び出し (項目の確認と編集を同時に要求する)
    return {
      stop_reason: "tool_use",
      content: [
        thinkingBlock(body),
        { type: "text", text: "テロップを作成します。" },
        { type: "tool_use", id: "toolu_1", name: "get_effect_items", input: { effects: ["テキスト", "フェード"] } },
        { type: "tool_use", id: "toolu_2", name: "edit_timeline", input: { operations: [
          { op: "create_object", ref: "t", effect: "テキスト", start: 0, duration: 3, layer: 5,
            values: [{ effect: "テキスト", item: "テキスト", value: "ありがとう" }, { effect: "テキスト", item: "まちがい", value: "1" }] },
          { op: "add_effect", target: { ref: "t" }, effect: "フェード", values: [{ item: "イン", value: "0.5" }] },
        ] } },
      ],
    };
  }
  if (step === 2) {
    const previous = body.messages[body.messages.length - 2];
    check(previous.role === "assistant" && previous.content[0].type === "thinking", "assistant content echoed unchanged");
    check(Array.isArray(last.content) && last.content.length === 2, "both tool results in one user message");
    check(last.content[0].tool_use_id === "toolu_1" && last.content[1].tool_use_id === "toolu_2", "tool_use ids");
    const edit = JSON.parse(last.content[1].content);
    check(edit.results[0].ok && edit.results[0].value_errors.length === 1, "value error reported to the model");
    check(!last.content[1].is_error, "partial failure is not a tool error");
    return {
      stop_reason: "tool_use",
      content: [{ type: "tool_use", id: "toolu_3", name: "get_object_detail", input: { layer: 5, time: 1 } }],
    };
  }
  if (step === 3) {
    check(JSON.parse(last.content[0].content).alias.includes("イン=0.5"), "alias returned");
    return {
      stop_reason: "tool_use",
      content: [{ type: "tool_use", id: "toolu_4", name: "view_reference_video", input: { file: "TEST", count: 2, detect_cuts: true } }],
    };
  }
  if (step === 5) {
    // 出力の上限で切れた応答の後は、切れた応答を履歴に入れず、出し直しの案内を足して再送してくる
    check(last.role === "user" && Array.isArray(last.content), "after max_tokens: last message is still the tool result message");
    const note = Array.isArray(last.content) ? last.content[last.content.length - 1] : {};
    check(note.type === "text" && note.text.includes("途中で切れた"), "after max_tokens: retry note appended");
    check(body.messages.length === truncatedAt, "after max_tokens: truncated assistant message not kept");
    return { stop_reason: "end_turn", content: [{ type: "text", text: "レイヤー5の0〜3秒にテロップを作成しました。" }] };
  }
  // 画像を返すツールの結果は、文章と画像を並べた内容で届く
  const parts = last.content[0].content;
  check(Array.isArray(parts) && parts.length === 5, "image tool result is a content array (summary + 2 x label/image)");
  if (Array.isArray(parts) && parts.length === 5) {
    const info = JSON.parse(parts[0].text);
    check(parts[0].type === "text" && info.cuts.length === 2 && info._images === undefined, "summary text without embedded image data");
    check(parts[1].type === "text" && parts[1].text.length > 0, "frame label");
    check(parts[2].type === "image" && parts[2].source.type === "base64" && parts[2].source.media_type === "image/jpeg", "image block");
    check(parts[2].source.data.startsWith("/9j/") && !/\s/.test(parts[2].source.data), "JPEG base64 without line breaks");
  }
  truncatedAt = body.messages.length;
  return { stop_reason: "max_tokens", content: [{ type: "tool_use", id: "toolu_5", name: "place_materials", input: {} }] };
}

const server = http.createServer((request, response) => {
  let data = "";
  request.on("data", (chunk) => (data += chunk));
  request.on("end", () => {
    const send = (status, object, headers = {}) => {
      response.writeHead(status, { "content-type": "application/json", ...headers });
      response.end(JSON.stringify(object));
    };
    if (request.url === "/problems") return send(200, problems);
    if (request.url.startsWith("/fail")) {
      return send(400, { type: "error", error: { type: "invalid_request_error", message: "mock failure" } });
    }
    check(request.url === "/v1/messages" && request.method === "POST", "POST /v1/messages");
    // anthropic-workspace-id が付いていれば Claude Platform on AWS 方式の要求として検査する
    const aws = request.headers["anthropic-workspace-id"] !== undefined;
    if (aws) {
      check(request.headers["anthropic-workspace-id"] === "wrkspc_test", "aws: workspace id header");
      check(request.headers["authorization"] === "Bearer test-key", "aws: Authorization Bearer header");
      check(request.headers["x-api-key"] === undefined, "aws: no x-api-key header");
      check(request.headers["anthropic-beta"] === undefined, "aws: no fallback beta header");
    } else {
      check(request.headers["x-api-key"] === "test-key", "x-api-key header");
      check(request.headers["authorization"] === undefined, "no Authorization header");
      check(request.headers["anthropic-beta"] === "server-side-fallback-2026-07-01", "anthropic-beta header");
    }
    check(request.headers["anthropic-version"] === "2026-10-21", "anthropic-version header");
    // 1回だけ混雑エラーを返して、やり直しを確認する
    if (!overloaded) {
      overloaded = true;
      return send(529, { type: "error", error: { type: "overloaded_error", message: "Overloaded" } }, { "retry-after": "1" });
    }
    let body;
    try {
      body = JSON.parse(data);
    } catch (e) {
      problems.push("request body is not JSON");
      return send(400, { type: "error", error: { type: "invalid_request_error", message: "bad json" } });
    }
    const broken = brokenBinding(body);
    if (broken) {
      bindingErrors++;
      return send(400, { type: "error", error: { type: "invalid_request_error", message: broken + ": Invalid `signature` in `thinking` block. The block is bound to a different conversation. Remove the block, or set `thinking.block_binding.prefix_mismatch_behavior` to \"drop_block\"." } });
    }
    send(200, { id: "msg_" + step, type: "message", role: "assistant", model: body.model, ...reply(body, aws), usage: {} });
  });
});
server.listen(Number(process.argv[2] || 8787), "127.0.0.1");
