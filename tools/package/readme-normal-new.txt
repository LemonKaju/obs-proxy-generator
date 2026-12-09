Video Proxy Generator @VERSION@ (@TITLE@ / Windows x64)
====================================================

OBS の録画 (または配信) の開始・停止に合わせて、動画編集ソフト用のプロキシ
(録画と総フレーム数・尺が完全一致)、別解像度の録画、WAV / FLAC の録音を
同時に書き出す OBS プラグインです。

対応環境
--------
- Windows x64
- @REQ@
- AAC の VBR を使う場合は CoreAudio AAC (iTunes などに同梱) が必要です。
  無い場合は CBR で記録します。
- 表示言語: 日本語・简体中文・繁體中文・한국어・English
  (OBS の言語設定に合わせて切り替わり、それ以外の言語では英語で表示)。

導入
----
1. OBS を終了します。
2. 以前の版を入れている場合は、先に次のフォルダを削除します (古い配置が残ると
   2 重に読み込まれるため。設定は別の場所にあるので消えません)。
     C:\ProgramData\obs-studio\plugins\obs-proxy-generator
3. この ZIP 内の「obs-proxy-generator」フォルダを、フォルダごと次の場所に置きます。
     C:\ProgramData\obs-studio\plugins\
   置いた後は次の構成になります (OBS 33 からの新しいプラグイン配置)。
     C:\ProgramData\obs-studio\plugins\obs-proxy-generator\obs-proxy-generator.dll
     C:\ProgramData\obs-studio\plugins\obs-proxy-generator\data\locale\ja-JP.ini (ほか)
4. OBS を起動し、「ツール」→「Video Proxy Generator」で設定します。

既定では「プロキシ作成」が 1 つ有効で、録画するたびに
  <録画フォルダ>\Proxies\<録画名>_Proxy.<拡張子>
が作られます。設定は次の場所に保存されます。
  %APPDATA%\obs-studio\plugin_config\obs-proxy-generator\config.json

アンインストール
----------------
OBS を終了し、C:\ProgramData\obs-studio\plugins\obs-proxy-generator を削除します。
設定も消す場合は上記の plugin_config\obs-proxy-generator フォルダも削除します。

使う時の注意
------------
- 本番の録画・配信の前に、実際に使う設定 (エンコーダー、出力の数、解像度) で
  テスト録画をして、録画ファイルと追加出力が正しくできることを確認してください。
  NVENC などで追加出力を複数使う場合は、同時に使えるエンコーダー数の上限に注意してください。
- 追加出力を作成できなかったときは、その出力だけを止め、録画・配信の終了後に
  メッセージで知らせます。
- OBS を更新したときは、もう一度テスト録画で確認してください。

既知の制限
----------
- エンコードが追いつかずフレーム落ちが起きると、録画と追加出力のフレームが
  ずれることがあります。
- 録画の一時停止には未対応です。
- 録画が簡易モードの「可逆圧縮」/ 詳細モードの「カスタム出力 (FFmpeg)」のときは、GPU エンコーダーは CPU 経由版に
  置き換えます (映像エンコーダーの「録画設定と同じ」は NVENC > AMD > Intel QSV > x264 の順で使えるもの)。圧縮音声 (AAC/FLAC など) の開始は最大で半パケット (AAC 約 10ms、
  FLAC 約 48ms) ずれます (WAV はサンプル単位で一致)。カスタム出力の出力先が URL のときは録画の長さが分からないため、
  末尾は推定になります。
- OBS の録画設定の「自動ファイル分割」には未対応です。有効な場合、追加出力は
  分割されず録画全体で 1 ファイルになり、分割された各録画ファイルとは一致しません。
- 「録画と総フレーム数・尺を完全一致させる」がオンの出力では、ファイル分割は使えません。
- FLAC 録音は末尾が録画と最大約 48ms ずれます (FLAC のフレーム単位でしか切れないため)。

ライセンス
----------
GPL-2.0 (同梱の LICENSE を参照)。ソースコードは別配布のソースコード ZIP にあります。
