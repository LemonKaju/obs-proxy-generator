# Video Proxy Generator (obs-proxy-generator)

OBS の録画 (または配信) の開始・停止に合わせて、次のファイルを同時に書き出す OBS プラグインです。

- 動画編集ソフト用のプロキシ (録画と **総フレーム数・尺が完全一致**)
- 別解像度の録画 (540 / 720 / 2K / 2.5K / 4K)
- WAV / FLAC の録音

仕様は [docs/spec.md](docs/spec.md)、設計と検証結果は [CLAUDE.md](CLAUDE.md) にあります。

## 対応環境

- Windows x64
- OBS Studio 30.2.3 以降 (下の表の各版で動作確認)
- AAC の VBR を使う場合は CoreAudio AAC (iTunes などに同梱) が必要です。無い場合は CBR で記録します。
- 表示言語: 日本語・简体中文・繁體中文・한국어・English。OBS の言語設定に合わせて切り替わり、それ以外の言語では英語で表示します
  (この README は日本語のみです)。

## ダウンロード

[Releases](https://github.com/LemonKaju/obs-proxy-generator/releases) から、お使いの OBS の版に合った ZIP を選んでください。
ポータブル版 OBS には、名前の末尾が `-portable` の ZIP を使います。

| OBS の版 | ZIP の名前 | 中身の DLL | プラグインの配置 |
|---|---|---|---|
| 33.0 以降 (33.0.3 で確認) | `…-obs33-windows-x64(-portable).zip` | A | OBS 33 からの新しい配置 |
| 32.1.2 / 32.2.2 | `…-obs32-windows-x64(-portable).zip` | A | 従来の配置 |
| 30.2.3 以降の 30.x、31.0 / 31.1 (30.2.3 / 31.0.4 / 31.1.2 で確認) | `…-obs30-windows-x64(-portable).zip` | B | 従来の配置 |

- DLL A は OBS 31.1 の SDK で、DLL B は OBS 30.2 の SDK でビルドしています。OBS 31.0 系は A を読み込めないため、
  31 系も B (`-obs30-` の ZIP) を使います。
- 33 向けと 32 向けは DLL は同じですが、プラグインの置き場所 (ZIP の中のフォルダ構成) が違います。
  OBS 32 以前は新しい配置を読み込めないので、必ず版に合った ZIP を使ってください。
- ソースコードは `obs-proxy-generator-<版>-source.zip` (全版共通) です。

## 導入

1. OBS を終了します。
2. バイナリ ZIP 内の `obs-proxy-generator` フォルダを `C:\ProgramData\obs-studio\plugins\` に置きます。
   - OBS 33 向け (OBS 33 からの新しいプラグイン配置):
     `...\plugins\obs-proxy-generator\obs-proxy-generator.dll` と `...\obs-proxy-generator\data\locale\*.ini`
   - OBS 32 / 31 / 30 向け (従来の配置):
     `...\plugins\obs-proxy-generator\bin\64bit\obs-proxy-generator.dll` と `...\obs-proxy-generator\data\locale\*.ini`
   - 以前の版から入れ替えるときは、先に古い `obs-proxy-generator` フォルダを削除してください
     (新旧の配置が両方あると 2 重に読み込まれます)。
3. OBS を起動し、「ツール」→「Video Proxy Generator」で設定します。

既定では「プロキシ作成」が 1 つ有効で、録画するたびに `<録画フォルダ>\Proxies\<録画名>_Proxy.<拡張子>` ができます。
設定は `%APPDATA%\obs-studio\plugin_config\obs-proxy-generator\config.json` に保存されます。

アンインストールは OBS を終了して `C:\ProgramData\obs-studio\plugins\obs-proxy-generator` を削除します。

### ポータブル版 OBS の場合

末尾が `-portable` のバイナリ ZIP を使い、中身をポータブル版 OBS のフォルダに展開します。
OBS 33 向けは `plugins\obs-proxy-generator\` (新しい配置)、32 / 31 / 30 向けは
`obs-plugins\64bit\obs-proxy-generator.dll` と `data\obs-plugins\obs-proxy-generator\locale\*.ini` (従来の配置) です。
ポータブル版 OBS は `C:\ProgramData\obs-studio\plugins` を読み込まないので、インストーラー版用と 2 重に動くことはありません。
設定は `<OBS のフォルダ>\config\obs-studio\plugin_config\obs-proxy-generator\config.json` に保存されます。

## 主な機能

- 出力ごとに、録画フォーマット (WebM 対応)、映像エンコーダーと詳細設定、リスケール、音声コーデック
  (AAC VBR/CBR、Opus、PCM、FLAC、ALAC)、音声トラック、保存先、ファイル分割を設定できます。
- 音声トラックは既定で「自動」です。開始時のプロファイルの録画 (配信ボタン同期の場合は配信) の音声トラックに
  合わせます。手動で選ぶこともできます。
- WAV / FLAC で音声トラックが 2 つ以上のときは、既定でトラックごとに別ファイル (`<録画名>_Track1.wav` など)
  に保存します。全トラックを 1 ファイルにまとめたい場合は、フォーマットに Matroska Audio (.mka) を選んでください。
- プリセット: プロキシ作成、WAV 録音 (4GB を超えると RF64 形式で 1 ファイル)、FLAC 録音、540/720/2K/2.5K/4K 録画、カスタム。
  解像度別の録画は、元の解像度が十分大きいときだけ選べます。
- 「録画と総フレーム数・尺を完全一致させる」は全プリセットで既定オンです。オフにすると B フレームが
  使えますが、末尾が録画と 1〜2 フレームずれることがあります。オンの間は (映像ありの出力の) ファイル分割は使えません。
- 同期対象は出力ごとに「録画ボタン」か「配信ボタン」を選べます。
- 録画が簡易モードの「可逆圧縮」や詳細モードの「カスタム出力 (FFmpeg)」でも、録画と同じフレームから開始し、
  録画ファイルの総フレーム数・音声の長さに合わせて終了します (AVI は録画ファイルのヘッダー、それ以外は停止後に
  録画ファイルを読んで数えます)。
- 保存先は既定で録画と同じフォルダです。設定画面の「保存先フォルダを指定する」で別のフォルダにできます
  (カスタム出力の出力先が URL のときは、そのフォルダか録画設定の録画フォルダに保存します)。
- 追加出力を作成できなかったとき (エンコーダーを初期化できない、書き込みに失敗したなど) は、その出力だけを止め、
  録画・配信の終了後にメッセージで知らせます。

## 使う時の注意

- 本番の録画・配信の前に、実際に使う設定 (エンコーダー、出力の数、解像度) でテスト録画をして、録画ファイルと
  追加出力が正しくできることを確認してください。NVENC などのハードウェアエンコーダーで追加出力を複数使う場合は特に、
  同時に使えるエンコーダー数の上限に注意してください。
- このプラグインは OBS の内部の仕組みに合わせて動いています。OBS を更新したときは、もう一度テスト録画で
  確認してください (動作確認済みの版は「対応環境」を参照)。

## 既知の制限

- エンコードが追いつかずフレーム落ちが起きると、録画と追加出力のフレームがずれることがあります。
- 録画の一時停止には未対応です。
- 録画が簡易モードの「可逆圧縮」/ 詳細モードの「カスタム出力 (FFmpeg)」のときは、GPU エンコーダーは CPU 経由版に
  置き換えます (映像エンコーダーの「録画設定と同じ」は NVENC > AMD > Intel QSV > x264 の順で使えるもの)。圧縮音声 (AAC/FLAC など) の開始は最大で半パケット (AAC 約 10ms、
  FLAC 約 48ms) ずれます (WAV はサンプル単位で一致)。カスタム出力の出力先が URL のときは録画の長さが分からないため、
  末尾は推定になります。
- OBS の録画設定の「自動ファイル分割」には未対応です。有効な場合、追加出力は分割されず録画全体で 1 ファイルになり、
  分割された各録画ファイルとは一致しません (設定画面に注意が表示されます)。
- FLAC 録音は FLAC のフレーム単位 (約 96ms) でしか切れないため、末尾が録画と最大約 48ms ずれます。
- 録画が GPU エンコーダー (NVENC など) で、追加出力に CPU エンコーダー (x264 など) を選ぶと、総フレーム数・尺は
  一致しますが絵が 1 フレームずれます (設定画面に注意が表示されます)。逆の組み合わせはプラグインが自動で
  CPU 経由版のエンコーダーに切り替えて揃えます。「録画設定と同じ」を選んでいれば常に一致します。
- NVENC のチューニング「超高品質」は B フレームが必須のため、完全一致の出力では「高品質」で記録します。

## ビルド

Visual Studio 2022 と CMake 3.28 以降が必要です。依存ファイル (OBS SDK 31.1.1 ほか) は初回の構成時に自動で取得されます。

```
cmake --preset windows-x64
cmake --build --preset windows-x64
```

出力は `build_x64/RelWithDebInfo/obs-proxy-generator.dll` です。

OBS 31 / 30 系向けは OBS 30.2.3 の SDK でビルドします (依存ファイルは `.deps-obs30` に別途取得されます)。

```
cmake --preset windows-x64-obs30
cmake --build --preset windows-x64-obs30
```

出力は `build_x64_obs30/RelWithDebInfo/obs-proxy-generator.dll` です。

配布用の ZIP は `pwsh -NoProfile -File tools/package/make-zips.ps1` で `dist/` に作られます (両方のビルドが必要です)。

## テスト

`tools/test/obs_harness.py` が、ポータブルコピーした OBS を obs-websocket で操作して録画を繰り返し、
ffprobe で録画と追加出力の総フレーム数・尺・音声を比較します (使い方は CLAUDE.md の「テスト」)。

## コードは AI 製です

Video Proxy Generator のコードと文書は、AI (Anthropic の Claude Code を使用) が書きました。
LemonKaju が手で書いたコードはありません。LemonKaju は目標を決め、判断をしました。
(OBS Studio と obsproject/obs-plugintemplate から取り込んだ部分は、それぞれの作者によるものです。)

## ライセンス

GPL-2.0 ([LICENSE](LICENSE))。OBS Studio と obsproject/obs-plugintemplate のコードを含みます。
