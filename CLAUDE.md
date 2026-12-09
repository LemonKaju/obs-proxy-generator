# OBS Video Proxy Generator

OBS の録画/配信の開始・停止に同期して、プロキシ動画や別解像度録画、WAV/FLAC 録音を同時に書き出す OBS プラグイン。
仕様の原本は [docs/spec.md](docs/spec.md)。仕様で迷ったらまずそこを読み、書かれていない判断は「判断メモ」に追記する。

## 最重要要件

- 追加出力は **元録画と尺・総フレーム数が完全一致** すること（編集ソフトがプロキシとして認識するため）。
- 検証は必ず ffprobe で行う:
  `ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=nb_read_frames,duration -of csv=p=0 <file>`
  元録画とプロキシで `nb_read_frames` が一致し、duration 差が 1 フレーム未満であること。

## 対象バージョン（Windows x64 のみ。macOS/Linux は保留）

| 系統 | 対象 OBS | 備考 |
|---|---|---|
| legacy-30 | 30.2.3 以降（30.x） | 別 DLL（SDK 30.2.3 でビルド）。グループ API はあり、パケットコールバックが無いので観察出力で代替 |
| （31 向け） | 31.0.x / 31.1.x | legacy-30 と同じ DLL・同じ ZIP（`-obs30-`）。31.0.x は依存（Qt 等 2024-09-12）が古く 31.1.1 SDK ビルドを読み込まない |
| legacy-32 | 32.1.2 / 32.2.2 | current と同一バイナリ（31.1.1 SDK ビルド）。2026-12-01 に両版で検証済み |
| current | 33.0 以降 | 開発機の OBS は 33.0.3 |

SDK バージョンは `buildspec.json` の `dependencies.obs-studio.version` で切り替える（現在はテンプレート既定の 31.1.1）。
系統ごとの差分はできるだけ `#if LIBOBS_API_MAJOR_VER` で吸収し、ブランチ分岐は最終手段にする。

## ビルド

```
cmake --preset windows-x64
cmake --build --preset windows-x64
```

- 出力: `build_x64/RelWithDebInfo/obs-proxy-generator.dll`
- OBS 30 系向け（legacy-30）: `cmake --preset windows-x64-obs30` / `cmake --build --preset windows-x64-obs30`
  → `build_x64_obs30/RelWithDebInfo/obs-proxy-generator.dll`。`buildspec-obs30.json`（SDK 30.2.3、deps 2024-05-08）と
  専用の依存フォルダ `.deps-obs30` を使う（`.deps` の 31.1.1 SDK を上書きしないため）。
  - テンプレートの `_setup_obs_studio` は OBS < 31 のとき `-A x64`（version 付きだと OBS 30 が arch 名に含めて壊れる）、
    かつ OBS 30 側の依存ダウンロード（prebuilt/Qt/CEF の再取得）を止めてこちらの deps を使わせる。
  - OBS 30 の SDK は CMake 設定を `cmake/<name>/` に置くので、プリセットで `libobs_DIR` 等を指定。
- OBS への配置（ユーザー単位）: OBS 33+ は新配置 `%ProgramData%\obs-studio\plugins\obs-proxy-generator\obs-proxy-generator.dll`
  と `...\obs-proxy-generator\data\`。32 以前は旧配置 `...\obs-proxy-generator\bin\64bit\` に dll。新旧を同時に置くと 2 重読み込み。
- 旧バージョン検証用 OBS はポータブル版を別フォルダに展開して使う（インストール済み 33.0.3 は触らない）

## 構成方針

- C++ (Qt6 Widgets) で設定ダイアログ、`obs-frontend-api` でツールメニュー登録とフロントエンドイベント購読。
- 同期トリガー: `OBS_FRONTEND_EVENT_RECORDING_STARTING/STOPPING`、配信同期は `STREAMING_*`。
- 追加出力は「同じ `video_t` / `audio_t` から自前の encoder + output を作る」。スケーリングはエンコーダー側
  (`obs_encoder_set_scaled_size` + `obs_encoder_set_gpu_scale_type`)。
- 設定は `obs_module_config_path()` 配下に JSON で保存。

## フレーム同期の仕組み（2026-12-01 技術検証済み、`src/sync-session.*`）

- **開始**: エンコーダーグループ (OBS 31+ `obs_encoder_group_*`) にメイン録画エンコーダー + 追加エンコーダー + ゲートを入れる。
  - メインのエンコーダーは STARTING 時点では出力に未設定のことがあるため、プロファイル設定から名前
    (`simple_video_recording` / `simple_video_stream` / `advanced_video_recording` / `advanced_video_stream`) で引く。
  - 追加出力の開始は Qt の QueuedConnection で「メインの obs_output_start の後」に回す
    （`obs_queue_task(OBS_TASK_UI)` は UI スレッドから呼ぶと同期実行されるので不可）。
  - **ゲート必須**: libobs は最後のメンバーが開始した直後の tick を start_timestamp にするが、その tick までに
    active 判定されていなかった（新規作成の GPU スケール）ミックスはそのフレームを受け取れず、永久に待ち続ける。
    何もしない 64x36 のゲートエンコーダーを最後（約100ms後）に開始し、レースに負けうるのをゲートだけにする。
  - 追加出力が開始に失敗してもグループを満たすため、null 出力で代わりにエンコーダーを回す（メイン録画を止めないため）。
  - ただしエンコーダー自体の初期化失敗（NVENC の同時数上限など）は null 出力でも救えず、グループ全員（メインも）が
    永久に待つ。そこで STARTING（グループ参加前・メインの obs_output_start 前）に
    `obs_output_initialize_encoders` で映像エンコーダーを初期化し、失敗した出力はグループに入れず捨てる（0.2.1）。
    ゲートも作成・初期化が済んでから最後に参加させる。副作用: こちらがメインより先に初期化されるため、
    同時数上限ちょうどの場合はメイン側が失敗する（OBS 本体のエラー表示が出る。無音で何も録れないよりは良いと判断）。
  - グループは全員開始後に `obs_encoder_group_destroy`（全員停止時に実破棄）。`obs_encoder_set_group(enc, NULL)` は
    エンコーダー側のポインタを消さないので使わない。
  - 前回の追加出力が止まり切る前にメインが再開すると、古いグループの start_timestamp を待ってメインが止まる。
    STARTING で前回分を force stop + 待機して防ぐ。
- **停止**: メイン出力の "stopping" シグナル（`obs_output_stop` 内で同期的に、メインの stop_ts 採取直前に呼ばれる）で
  追加出力を止める。ビデオ tick 直前 2ms 以内なら tick 通過まで待ってから止める（両者の stop_ts を同じフレーム区間に置く）。
- **末尾**: muxer は「到着順で最初に dts >= stop_ts のパケットが来た所」で切るため、メインは
  - B フレームありだと末尾の PTS に穴が開く（尺が 1〜2 フレーム伸びる。x264 では 7/10 回）
  - 映像遅延が大きいと停止直前の音声パケットを取りこぼす（x264 で毎回 1 パケット）
  → `SyncSession::OnMainPacket` がメイン出力のパケットコールバック（= muxer への到着順）から
  メインが実際に残した集合を計算して `CutPlan`（映像フレーム数・末尾 PTS 一覧・音声の最終 sys_dts）を確定する。
- **sync-mux 出力 (`src/sync-mux-output.*`)**: OBS 同梱の `obs-ffmpeg-mux(.exe)` をパイプで直接駆動する自前出力。
  直近 3 秒分のパケットを保留し、停止後 CutPlan が確定して必要なパケットが揃ったら、
  メインと同じフレーム数・PTS（末尾は付け替え）・音声範囲で書き出す。コンテナは拡張子で決まる（ffmpeg-mux 任せ）。
  - パイプ形式 (`ffm_packet_info`) は 30.2〜33.0 で不変。ただし **OBS 32 以降は音声パラメータに priming(padding)
    引数が 1 つ増える**。`obs_encoder_get_priming_samples` は 32+ のみなので実行時に GetProcAddress で解決。
  - `obs_output_get_type_data()` は出力「種類」のデータを返す（インスタンスではない）。インスタンス参照は自前の表で。
  - 追加出力のエンコーダーは B フレーム無効（x264opts `bframes=0`）が前提（dts==pts で付け替えられるように）。
  - 末尾付け替えは pts だけ。dts は連続のまま（MP4/MOV の尺は dts 差分の合計なので、ずらすと尺が伸びる）。
- **検証結果 (OBS 33.0.3, x264, 60fps)**: simple/adv × mkv/Hybrid MP4、配信エンコーダー共用の各設定で
  総パケット数・映像尺が全回一致、先頭フレーム一致、音声パケット数とタイムスタンプ一致。
  - メイン末尾に B フレームの穴がある回は、プロキシ最終 1〜3 フレームの絵が数フレーム前のもの（尺・PTS は一致）。
  - Hybrid MP4 のみ音声尺メタデータが 1ms（48 サンプル）違う: OBS mp4_output と FFmpeg の priming 表現差。パケットは同一。
  - メイン側は末尾の B フレームが参照先を失ってデコード不能なことがある（OBS 本来の挙動）。比較は `-count_packets` で。
- 既知の制限: エンコード遅延でフレームスキップが起きると、メインとスケール済みミックスでスキップが揃う保証はない（未対策）。

## 可逆圧縮 / カスタム出力 (FFmpeg) との同期（2026-12-08、`src/sync-session-raw.cpp`）

- 本体は `ffmpeg_output`（エンコーダーなし、生フレームを video_t から直接受け取る）。グループは使えない。
- **開始**: video_output は入力を接続順に（再帰 mutex 下で、毎回 inputs.num を読み直して）呼ぶ。
  STARTING で本体より先に観察入力 (RawFrameFirst) を接続し、毎フレーム探り入力 (RawFrameAfterMain) を末尾へ
  付け直す。探り入力が本体の `obs_output_get_total_frames` == 1 を見たフレームが本体の先頭。その場で
  `SyncMuxBegin`（`obs_output_begin_data_capture`）→ こちらのエンコーダーが末尾に追加され同じフレームを受け取る。
  - 重い準備（エンコーダー初期化）は STARTING で済ませる（sync-mux raw 型は start で capture せず、
    `SyncMuxOpen` でパス確定・パイプ起動、`SyncMuxBegin` で capture）。
  - 映像は CPU 経路のみ（テクスチャエンコーダーは `CpuPathTwin`）。「録画設定と同じ」映像エンコーダーは
    NVENC > AMD > Intel QSV > x264 の H.264 で使えるもの（`RawMainFallbackVideoEncoder`）。
  - 縮小は GPU（通常録画と同じ別ミックス）。ミックスは別スレッドの別配信列だがタイムスタンプは同じなので、
    ミックスごとの観察入力 (RawMixFrame) が「本体側で そのタイムスタンプの判定が済む」まで待ち（最大 200ms）、
    t0 と同じフレームならその場で開始。ミックスは開始前から回すため何もしないエンコーダー (mix keeper) を載せる。
    （CPU 縮小は obs-nvenc 31+ が encodeWidth を video_t の大きさで初期化するため壊れる。）
  - 映像ヘッダー (extradata) は NVENC だと最初のフレーム後にしか無い → 最初の映像パケットまでヘッダー送出を待つ。
- **音声開始**: 本体の音声は prepare_audio により「最初の音声受信時点の最新映像フレーム (last_video_ts)」から、
  サンプル単位（切り捨て）で始まる。audio-io は新しい入力から呼ぶので、本体の activate で接続した観察入力が
  本体より先に各パケットを見る。その時点の配信番号と先頭フレーム番号から開始位置を再現（`ResolveAudioStartLocked`）。
  - こちらの音声エンコーダーは keeper 出力（音声のみ）で録画前から回し、パケットを `SyncMuxPushAudio` へ。
    sync-mux が開始位置で切って pts を 0 起点にずらす。PCM はサンプル単位、圧縮音声は最も近いパケット境界。
  - 単一種別の出力（raw 型 sync-mux, keeper）に来るパケットは参照カウント付きでない（エンコーダー自身のバッファ）。
    `obs_encoder_packet_ref` するとヒープ破壊 → 自前でコピー (`packet_copy_tail`)。
- **終了**: ffmpeg_output はエンコーダーを flush しない（x264 等は遅延分の末尾フレームが失われる）ので、
  本体ファイルから長さを得る。AVI はヘッダー (strh の dwLength) を読む（ffmpeg が trailer で総数を書く）。
  それ以外は OBS 同梱の FFmpeg (avformat-6x.dll) を実行時に読み込みパケットを数える（`src/media-probe.*`、
  使う構造体は 6.1〜8.0 で不変の先頭メンバーのみ）。B フレームの末尾の穴も tail pts で再現。
  URL 出力・16GB 超は停止時点までの配信フレーム数で推定。
- 停止直後は本体ファイルがまだ開いている（ffmpeg_deactivate 中）ことがあるので 200ms 間隔で再試行。
- 本体の開始失敗: ffmpeg_output は自分のスレッドで capture を始めるので `obs_output_active` では判定できない。
  `obs_output_start` が成功時に同期的に出す "starting" シグナルで判定し、無ければ StartExtrasRaw で後始末する
  （スレッド側で失敗した場合は STOPPED で終わる）。
- ミックスの観察入力の待ちは最大 2 フレーム分（下限 20ms）。同じ縮小設定の OBS 本体の出力がミックスを共用しうるため。
- 長さを数えるスレッド (`probe_thread`) はセッションが持ち、Teardown で中断・join する（OBS 終了時の DLL 解放後に
  動かないように）。結果は weak_ptr でセッションが生きていれば適用。
- 検証 (OBS 33.0.3 / 32.2.2 / 32.1.2 / 31.1.2 / 31.0.4 / 30.2.3): 可逆圧縮・カスタム出力 AVI/utvideo・
  MKV/libx264 で総フレーム数・先頭/末尾フレーム一致、WAV は開始・終了ともサンプル一致（ハーネスで PCM を比較）。
  URL 出力は `rtsp://192.168.2.2:17557/claude_test`（ユーザーが用意したテスト用サーバー）で確認。
- ハーネス: `--variant simple-lossless | adv-ffmpeg-avi | adv-ffmpeg-mkv | adv-ffmpeg-url --url <URL>`、
  `--save-dir <dir>` でプラグインの保存先指定。
- `--fail-encoder <preset>` で、そのプリセットの映像エンコーダーを初期化に必ず失敗するもの（環境変数
  `OBS_PROXY_GENERATOR_TEST_FAIL_ENCODER` のときだけ登録されるテスト用エンコーダー）に差し替える。
  その出力のファイルが無いこと、録画本体と他の出力が正常なことを確認する（通常モードのみ）。

## 設定と出力（`src/config.*`, `src/settings-dialog.cpp`, `src/properties-view.*`）

- 設定は `obs_module_config_path("config.json")`。出力ごとに `preset` を持ち、ファイルに無い項目はそのプリセットの値で補う。
- 映像エンコーダー設定はエンコーダー id ごとに保存。未編集なら「OBS 既定値 + 品質(CRF/CQP/ICQ のどれか)」。
- 出力ごとの `exact`（完全一致）: 全プリセットで既定オン（追加録画からさらにプロキシを作る用途のため）。
  オンは B フレームを作成時に無効化（`bf`=0、QSV は `bframes`=0、x264 は x264opts にも `bframes=0`）し、
  末尾を CutPlan で合わせる。ユーザーが任意でオフにすると B フレーム可、映像末尾は OBS の muxer と同じ
  「sys_dts < stop」で切る（開始は同期）。UI にはプロキシ用途ではオン必須である旨を常時表示。
- フォーマット変更時は互換性のないエンコーダーをリセット（OBS 設定画面と同じ意図）。WebM は常に
  AV1（NVIDIA > AMD > Intel > SVT-AV1。AOM は遅いので自動選択しない）+ Opus を自動選択。
- 音声トラックは既定で「自動」(`audio_tracks_auto`): 開始時のプロファイルから OBS 本体と同じ規則で決める
  （`MainAudioTracks`。簡易: 録画は RecTracks、品質「配信と同じ」/FLV はトラック 1、配信はトラック 1。
  詳細: 録画は RecTracks（FLV は FLVTrack、0 なら TrackIndex）、配信は TrackIndex）。手動にすると `audio_tracks`。
- WAV/FLAC は 1 ファイル 1 トラックしか持てない。複数トラック時は常にトラックごとの出力に分ける
  （`SplitPerTrack`、名前に `_Track<n>`）。全トラックを 1 ファイルにするにはフォーマットに Matroska Audio (.mka)。
  0.2.1 までの「1 つのファイルにまとめる (.mka)」（`audio_split_tracks=false`）は WAV と .mka が同時に選べて紛らわしい
  ため 0.2.2 で廃止。保存済みの設定は読み込み時に format を mka に移す（ハーネスの `wav:onefile` で確認）。
- AAC CBR の既定は 256kbps（Opus は 192）。上限は 6144bit×ch×rate/1024 を 32kbps 単位に切り下げ
  （48k 2ch=576、44.1k 2ch=512）。CoreAudio は自身が示す候補のみ。VBR 不可のエンコーダーでは自動で CBR。
- 「録画設定と同じ」音声 = メイン出力の音声エンコーダーをそのまま共用（音声パケットが完全に同一）。
- 音声のみの出力は何もしない「アンカー」映像エンコーダー（1 バイト/フレーム）をグループに入れ、
  libobs の音声ペアリングで開始サンプルを揃える。sync-mux は映像を書かず（has_video=0）、
  末尾は「メイン音声の終端 = 最後に残したパケットの sys_dts + 1 パケット長」まで。PCM はサンプル単位で切る。
- FLAC は OBS がエンコーダーを flush しないので STREAMINFO の総サンプル数が 0 のまま → 書き出し後に補完。
- サイズ分割は ffmpeg-mux の CHANGE_FILE（OBS 本体の分割と同じ手順、2 つ目以降は `_part2` 等）。
  映像ありで完全一致オンの出力は分割不可（UI で暗転、実行時も split_bytes=0）。音声のみ出力は分割可。
- OBS 本体の自動ファイル分割（詳細モード `AdvOut/RecSplitFile`）には非対応。分割位置はメインのキーフレームで
  決まり、追加出力側に同じフレームでキーフレームを強制する API が無いため。追加出力は録画全体で 1 ファイルの
  まま書き、UI に注意表示＋ログに警告を出す。なお分割モードの OBS は各ファイルの音声 dts を 0 起点に詰めるため、
  録画本体の音声が AAC プライミング分（CoreAudio で 44ms）映像より遅れて書かれる（追加出力側は映像と一致）。
- **OBS 32 系の Hybrid MP4 (mp4_output)**: mp4-mux の最終 flush が各トラックの最後のパケット（到着順）を
  書かない（33.0 で修正）。メインが `mp4_output` かつ OBS < 33 のとき、CutPlan から映像の最後に届いたフレームと
  音声の最後のパケットを除く（`main_drops_last_packet`）。
- 配信同期: STREAMING_STARTING/STOPPED。保存名は録画と同じ書式で開始時刻から生成。
- 失敗の通知 (`src/notices.*`): 追加出力の作成・初期化・開始・書き出しの失敗を記録し（どのスレッドからでも可）、
  その対象の録画/配信が止まり、こちらのセッションも全部終わった時点で非モーダルのメッセージを出す（録画中は出さない）。
  書き出し失敗は追加出力の "stop" シグナルの code != SUCCESS で拾う。
- UI スレッドへの後回し（`post_to_ui` / `run_later` / `SyncSession::Later`）は専用の QObject を受け手にし、
  プラグイン終了時（teardown_all）に破棄して未実行のタイマー・イベントを捨てる（OBS は終了時に DLL を解放するため、
  QCoreApplication に残った関数オブジェクトが解放後のコードを指さないように）。`Later` は Teardown 後は何もしない。
- 本体と同じファイル名: MakePath は録画ファイルのパスを常に避ける（本体ファイルがまだ作られていない瞬間もあるため）。
  設定画面は「録画と同じ」か、録画と同じ拡張子でサブフォルダ・末尾が空なら止める。
- 保存先: 既定は録画と同じフォルダ。`custom_save_dir` + `save_dir`（全体設定）で固定フォルダ。録画ファイルが
  無いとき（配信・URL 出力）は save_dir、未指定なら録画設定の録画フォルダ（詳細モードは RecFilePath）。

## テスト

- `py -I tools/test/obs_harness.py --variant simple-mkv --runs 10 --codes --outputs proxy,720,wav,flac`
  - `--obs .test/obs3212`（32.1.2）/ `.test/obs3222`（32.2.2）/ 既定 `.test/obs33` で版を切り替え。
    展開元は `.test/dl` の公式ポータブル ZIP（GitHub 公開の SHA-256 と照合済み）。global.ini の LastVersion は
    obs64.exe の版から自動設定。
  - `--main-split` で OBS 本体の自動ファイル分割（詳細モード、15 分）をオンにした設定を作る。
  - `--outputs` はプリセット id の列。WAV はメイン音声の終端（パケットの pts+duration、DURATION タグは
    priming を含むので不可）と比べ 1.5ms 以内、FLAC はパケットが約 96ms なので 60ms 以内で合格。
  - `--ui-shot <png> [--ui-row N] [--ui-scroll px]` で設定画面だけ開いてスクリーンショット
    （環境変数 `OBS_PROXY_GENERATOR_OPEN_SETTINGS` / `OBS_PROXY_GENERATOR_SCROLL` によるテスト用フック）。
  - `.test/obs33` に OBS をポータブルコピーして使う（ユーザーの OBS 設定に触れない）。obs-websocket は
    ポータブル側の設定でのみ有効化（ポート 4466、ランダムパスワード）。
  - テスト映像はフレーム番号を 16 本の白黒ストライプで描いたもの。先頭/末尾フレームの番号を両ファイルで比較する。

## 作業ルール

- ユーザーは OBS の GUI 操作を担当。Claude はビルド・配置・ffprobe 検証まで自動で行う。
- コード整形は `.clang-format` (OBS 標準) に従う。
- コミットは機能単位。`master` には直接コミットしない。

## 判断メモ

- 2026-12-01: AAC の VBR は OBS 同梱エンコーダーが全て CBR 固定のため、自前の CoreAudio エンコーダー
  (`src/coreaudio-aac.cpp`, id `obs_proxy_generator_aac_vbr`, INTERNAL) を実装。AAC-LC、VBR 品質 0〜127（既定 127）。
  音声エンコーダーが「自動選択」/CoreAudio AAC かつ VBR のときに使う。CoreAudio が無い・他エンコーダー指定時は CBR 320kbps。
  ビルド対象 SDK (31.1) には get_priming_samples が無いので、プライミング (2112) は sync-mux が直接
  ffmpeg-mux に渡す（渡さないと OBS 32+ で映像尺が 44ms 伸びる）。CoreAudioToolbox は iTunes 同梱のものが開発機にある。
- 2026-12-01: FFmpeg AAC の VBR は見送り（OBS の ffmpeg_aac は bitrate しか受けない。自前実装は FFmpeg の
  構造体レイアウトに依存し、OBS のバージョンごとに壊れうる）。libfdk_aac も OBS 側が CBR 固定。
  libfdk の VBR はユーザー提供 DLL を実行時ロードする方式なら可能（未着手）。
- 2026-12-06: OBS 33 からプラグインマネージャーが新配置（`plugins/<name>/<name>.dll` + `<name>/data`、
  ポータブルは `<OBS>/plugins/<name>/`）を読み、旧配置は "Legacy" 扱い（33.0.3 でも読み込みは可）。将来に備え
  OBS 33 向け ZIP のみ新配置（`make-zips.ps1` の `layout = 'new'`）。32 以前は新配置を読まないので旧配置のまま。
  テストは `obs_harness.py --layout new`。
- 2026-12-01: OBS 31 向けは legacy-30 の DLL を配布（31.0.4 は 31.1.1 SDK ビルドを "not loaded" で拒否、
  30.2.3 SDK ビルドは 31.0.4 / 31.1.2 とも動作）。配布 ZIP は `tools/package/make-zips.ps1` で作る。
  2026-12-06: 中身が obs30 版と同一（説明書の表記のみ違い）だったため obs31 版は廃止し、obs30 版を 30 / 31 兼用にした。
- 2026-12-01: GPU（テクスチャ）エンコーダーと CPU（raw）エンコーダーでは、同じタイムスタンプのフレームの中身が
  1 フレームずれる（GPU 側が 1 フレーム先）。完全一致の出力はメインと同じ経路にする: メインが CPU 経路で
  こちらが GPU 経路なら同メーカーの CPU 経由版（`*_soft` / `*_fallback_amf` 等、`CpuPathTwin`）に自動で置き換え、
  逆（メイン GPU・こちら CPU）は直せないので UI に警告。「録画設定と同じ」は常に一致。
- 2026-12-01: obs-nvenc はチューニング "uhq" で B フレームを最低 4 に強制する。完全一致時は "hq" に置き換え、
  UI では uhq を選べなくし、`bf`/`bframes`/`bframe_ref_mode` は非表示。AMF/QSV は bf=0 を守る（強制なし）。
- 2026-12-01: 30 系向け（legacy-30）は SDK 30.2.3 でビルドした別 DLL（OBS は自分より新しい SDK のプラグインを
  読み込まない）。30.2.3 にもエンコーダーグループはあり開始同期は共通。パケットコールバック（31.0+）が無いため、
  メイン出力と同じエンコーダーにつないだ観察専用出力（`obs_proxy_generator_observer`）を追加出力より先に開始し、
  その interleave 済みパケット列で CutPlan を計算する（`#if LIBOBS_API_MAJOR_VER < 31`）。
- 2026-12-01: 32 系向けは 33 版と同じ DLL を配布（SDK 31.1.1 でビルドしているため両方で読み込める。
  プラグイン置き場 `%ProgramData%\obs-studio\plugins` も 32.1.2 から有効）。版差は実行時判定で吸収
  （ffmpeg-mux の priming 引数: 32+、Hybrid MP4 の末尾: <33）。ZIP は対象版を名前に入れて別々に作る。
- 2026-12-01: ツールメニュー名は Qt のニーモニック対策で `&&`（ToolsMenu キーのみ）。
- 2026-12-01: 日本語 UI の英語由来の記号（括弧・スラッシュ等）は半角。
- 2026-12-09: UI 言語は ja-JP / zh-CN / zh-TW / ko-KR / en-US（0.2.1）。用語は OBS 本体の各言語の訳に合わせる
  （例: 录像/录制・直播、錄影・串流、녹화・방송、自定义输出/自訂輸出/임의 출력 (FFmpeg)）。それ以外の言語は
  `OBS_MODULE_USE_DEFAULT_LOCALE(..., "en-US")` により英語。キーを追加したら 5 ファイルすべてに入れる。
  README・配布 ZIP の説明書は日本語のみ（各自が機械翻訳する想定）。ハーネスの `--lang <code>` で OBS の言語を切り替えて
  `--ui-shot` で表示確認できる。
- 2026-12-01: 設定画面のスクリーンショットは PrintWindow でダイアログ単体を描画する（画面コピーはユーザーの
  他ウィンドウが写り込むため禁止）。
- 2026-12-01: プリセットの出現条件は「長い方」で判定（720=1280, 2K=1920, 2.5K=2560, 3K=2880, 5K=5120）。
  720 のバイキュービック/ランチョス切替は追加時の解像度で決める。
- 2026-12-01: リスケールは拡大しない。「リスケールする」チェック（OBS 同様）を設け、オンのときのみ両方自動を禁止。
- 2026-12-01: 既存ファイルとぶつかる保存名は上書きせず ` (2)` を付ける。WAV 分割の 2 つ目以降は `_part2`。

- 2026-12-01: プラグイン名は当初 `obs-proxy-recorder` / "Proxy & Sync Recorder for OBS"。OBS 33 版完成時に `obs-proxy-generator` / "Video Proxy Generator" へ改名（DLL・plugins フォルダ・plugin_config フォルダ・内部 ID・テスト用環境変数 `OBS_PROXY_GENERATOR_*` も同名に統一）。公開時にメールは GitHub の非公開用アドレス、website は GitHub リポジトリ URL（LemonKaju/obs-proxy-generator）に変更（2026-12-06）。
- 2026-12-10: WAV は ffmpeg-mux の muxer 設定 `rf64=auto` で書く（4GB 以下は先頭に JUNK チャンクが付くだけの通常 WAV、
  超えたら終了時に RF64 へ書き換え）。WAV プリセットの既定は分割なし（以前は 4095MB で分割）。分割はオプションで残し、
  設定画面に RF64 の注意を表示。保存済み設定の `split` はそのまま。4.3GB の WAV を obs-ffmpeg-mux に直接流して
  RF64 ヘッダー・長さ・末尾サンプルを確認済み。
- 2026-12-01: テンプレート (obsproject/obs-plugintemplate) を取り込み、リモート名は `upstream`。
