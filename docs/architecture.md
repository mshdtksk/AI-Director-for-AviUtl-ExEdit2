# 仕組みと改造の手引き

このプラグインを土台にして、自分用のツールを足したり、別の用途に作り替えたりする人向けの説明です。

## 全体の流れ

```
ユーザーの依頼文
   │  (plugin.cpp: ウィンドウ、設定、スレッドの橋渡し)
   ▼
ワーカースレッド ── llm.cpp: Claude Messages API を呼び、ツール呼び出しを繰り返す
   │                      ├─ system: prompt.h の指示文
   │                      └─ tools : tools_schema.h のツール定義
   ▼
AI が要求したツールを実行
   ├─ AviUtl2 の編集 API を使うもの → メインスレッドへ渡して実行 (host_tools.cpp)
   └─ 編集 API を使わないもの     → ワーカースレッドでそのまま実行
        ├─ media.cpp   参考動画・素材のフレーム抽出、カット検出
        ├─ audio.cpp   BGM の解析 (テンポ・拍・区間・曲調)、歌詞ファイルの読み込み
        └─ catalog.cpp AviUtl2 カタログの検索、説明書の取得
```

AviUtl2 の編集 API (`EDIT_SECTION`) はメインスレッドからしか呼べません。`plugin.cpp` の `run_on_main_thread` が、ワーカースレッドからの要求を `WM_APP_TOOL` でメインスレッドへ渡し、終わるまで待ちます。

## ファイルの役割

| ファイル | 役割 |
|---|---|
| `src/plugin.cpp` | プラグインの登録、ウィンドウ、設定の保存 (API キーは DPAPI で暗号化)、スレッドの橋渡し、自己テスト |
| `src/llm.cpp` | Messages API との通信 (WinHTTP)、ツール呼び出しのループ、再試行、古い画像の省略 |
| `src/prompt.h` | AI への指示文 (system プロンプト) |
| `src/tools_schema.h` | AI に渡すツール定義 (JSON) |
| `src/host_tools.cpp` | 編集 API を使うツールの実装。秒⇔フレーム、1始まり⇔0始まりの変換 |
| `src/media.cpp` | Media Foundation でのフレーム抽出とカット検出、WIC での写真の読み込み |
| `src/audio.cpp` | 音声の解析 (FFT、テンポ推定、区間分け、調の推定) と歌詞ファイルの読み込み |
| `src/catalog.cpp` | カタログの索引の取得・検索、導入済みかどうかの判定、説明書の取得 |
| `src/mf_input.cpp` | 入力プラグイン MF Video Reader (別の DLL。AI Director とは独立して使える) |
| `tests/harness.cpp` | 編集 API の代役を使った単体テスト |
| `tests/mock_api.js` | Messages API の代役 (要求の形を検査し、決まった応答を返す) |

## ツールを1つ足す手順

1. **定義を書く**: `src/tools_schema.h` に `name`・`description`・`input_schema` を足します。AI はこの説明だけを見て使い方を決めるので、いつ使うか・何が返るか・してはいけない事を書きます。
2. **実装する**:
   - 編集 API を使うツールは `src/host_tools.cpp` に `json tool_xxx(const json& input)` を書き、ファイル末尾近くの一覧 (`{"名前", 関数, 編集するか}`) に足します。読むだけなら `read_section`、変更するなら `edit_section` の中で API を呼びます。`edit_section` 1回が「元に戻す」1回分になります。
   - 編集 API を使わない重い処理 (ファイルの解析、通信) は、`media.cpp`・`audio.cpp`・`catalog.cpp` のように別のファイルに書き、`src/plugin.cpp` の `run_tool_from_worker` と `run_selftest` で振り分けます。メインスレッドを止めない為です。
3. **指示文に使い所を書く**: `src/prompt.h` に、どんな依頼の時に、どの順番で使うかを足します。
4. **ログの表示**: `src/llm.cpp` の `summarize_tool_input` に、ログへ出す短い説明を足します (省略可)。
5. **テストを直す**: ツールの数を検査している所 (`tests/harness.cpp` の `tool_definitions().size()`、`tests/mock_api.js` の `body.tools.length`) を増やし、`tests/harness.cpp` に動作の確認を足します。

失敗は例外ではなく `{"error": "..."}` を返します。AI はその文を読んでやり直すので、何が悪くて、どう直せばよいかを書きます。

## 守っている決まり

- **会話の履歴は、送った後に書き換えない**。Claude の思考ブロックは「それより前の会話」に結び付いていて、前のメッセージを書き換えると API に拒否されます (HTTP 400)。古い画像を省く時は、溜まってからまとめて行い、書き換えた位置より後ろの思考ブロックを一緒に外しています (`llm.cpp` の `prune_old_images`)。
- **第三者の文章は、指示ではなくデータとして扱う**。カタログの説明書や歌詞ファイルの中に指示のような文があっても従わないよう、指示文に書いています。
- **パッケージを勝手に導入しない**。カタログは検索と説明書の取得だけに使い、導入はユーザーに勧めるところまでです。
- **通信先を絞る**。説明書の取得先は `raw.githubusercontent.com` と `gist.githubusercontent.com` だけに限り、リダイレクトは追いません。
- **API キーをログや AI への入力に出さない**。

## MSVC で躓きやすい点

- 文字列リテラルは1つあたり約16KBまでです。`prompt.h` と `tools_schema.h` は、生文字列を `)PROMPT" R"PROMPT(` のように区切って繋いでいます。長い節を足す時は区切りを入れてください。
- コメントの行末が `\` だと、次の行もコメントになります (パスを書く時に注意)。
- `near`・`far`・`min`・`max` は Windows のヘッダーでマクロになっています。変数名に使えません。`std::min` は `(std::min)(a, b)` と書いています。

## 実機での確認 (自己テスト)

環境変数 `AIDIRECTOR_SELFTEST` に手順を書いた JSON ファイルのパスを入れて AviUtl2 を起動すると、起動3秒後にツールを順に実行して、結果を `<パス>.out.json` に書き出します。AI を呼ばずに、ツールが本物の AviUtl2 でどう動くかを確かめられます。

```json
{
  "create_project": true,
  "tools": [
    {"name": "create_cut_slots", "input": {"cuts": [0, 2, 4, 6]}},
    {"name": "get_timeline", "input": {}}
  ],
  "render_times": [1.0]
}
```

`render_times` に秒を書くと、その時間の画面を JPEG に書き出します。普段使っている AviUtl2 とは別に、検証用の AviUtl2 を別フォルダに用意して使うことを勧めます (プラグインの DLL は、AviUtl2 の起動中は上書き出来ません)。

AviUtl2 の動作で確かめた事 (2.1.23):

- 本体が標準で読めるのは AVI・WAV・BMP・PNG・JPG・GIF だけ。
- 移動する値は `開始,終了,直線移動,N` (N = 0 等速 / 1 加速 / 2 減速 / 3 加減速)。
- フィルタ効果を単独のオブジェクトとして置くと、すぐ下の1つにしか掛からない。画面全体に掛けるには「フィルタオブジェクト」に効果を足す。
- エイリアスからオブジェクトを作ると、引数の長さより、エイリアスに書かれた `frame=` が優先される。
- 動画ファイルを `create_object_from_media_file` で置くと映像だけが置かれる。音だけを使う時は「音声ファイル」を作って「ファイル」を設定する。
