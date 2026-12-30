# 開発に参加する方へ

不具合の報告、改善の提案、プルリクエストを歓迎します。

## ビルドとテスト

必要なもの: Windows 10 / 11 (64bit)、Visual Studio 2022 (または Build Tools) の「C++ によるデスクトップ開発」、Node.js (テストの模擬 API 用)。

```powershell
.\build.ps1
```

```powershell
.\scripts\run_tests.ps1
```

テストは AviUtl2 本体を起動せずに動きます。全部が `ok` で、最後の `mock API problems` が `[]` なら成功です。

## プルリクエストの前に

- `.\scripts\run_tests.ps1` が通ること。
- ツールを足した・変えた時は、`src/tools_schema.h` (定義)・`src/prompt.h` (使い所)・テスト・`README.md` を合わせて直すこと。手順は [docs/architecture.md](docs/architecture.md) にあります。
- AviUtl2 の動作に依存する変更は、実機 (自己テスト) で確かめた内容を説明に書くこと。
- API キー、個人のファイルパス、他人の著作物 (動画・画像・音声・歌詞) をコミットしないこと。

## 書き方

- C++20、MSVC。外部のライブラリは増やさない方針です (Windows 標準の API と、同梱の nlohmann/json だけ)。
- コメントと、AI・ユーザーに見せる文は日本語です。
- ツールの失敗は例外ではなく `{"error": "..."}` で返します。
