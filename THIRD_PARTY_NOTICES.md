# 同梱している第三者のソフトウェア

このリポジトリには、次のソフトウェアを同梱しています。どちらも MIT License です。

## AviUtl ExEdit2 Plugin SDK

- 場所: `third_party/aviutl2_sdk_mirror/include/aviutl2_sdk/`
- 著作権: Copyright (c) 2025 Kenkun
- ライセンス: MIT License (全文は `third_party/aviutl2_sdk_mirror/license.txt`)
- 入手元: 有志による非公式ミラー <https://github.com/aviutl2/aviutl2_sdk_mirror> (ヘッダーのみを同梱)

## JSON for Modern C++ (nlohmann/json) 3.12.0

- 場所: `third_party/nlohmann/json.hpp`
- 著作権: Copyright (c) 2013-2025 Niels Lohmann
- ライセンス: MIT License (ファイル先頭の SPDX 表記のとおり。全文は <https://github.com/nlohmann/json/blob/develop/LICENSE.MIT>)
- 入手元: <https://github.com/nlohmann/json>

## 実行時に利用する外部のサービスとデータ

次のものは同梱していません。プラグインが実行時に通信して利用します。

- Claude API / Claude Platform on AWS (Anthropic)。利用者自身の API キーが必要です。
- [AviUtl2 カタログ](https://a2cw.sevenc7c.com/) の索引 (<https://github.com/Neosku/aviutl2-catalog-data>)。パッケージの検索と説明書の取得にだけ使い、パッケージの導入は行いません。
