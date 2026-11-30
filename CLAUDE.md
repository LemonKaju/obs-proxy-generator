# OBS Proxy & Sync Recorder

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
| legacy-30 | 30.2.3 以降 | エンコーダーグループ API が無い可能性が高い → 別の同期方式が必要 |
| legacy-32 | 32.1.2 / 32.2.2 | |
| current | 33.0 以降 | 開発機の OBS は 33.0.3 |

SDK バージョンは `buildspec.json` の `dependencies.obs-studio.version` で切り替える（現在はテンプレート既定の 31.1.1）。
系統ごとの差分はできるだけ `#if LIBOBS_API_MAJOR_VER` で吸収し、ブランチ分岐は最終手段にする。

## ビルド

```
cmake --preset windows-x64
cmake --build --preset windows-x64
```

- 出力: `build_x64/RelWithDebInfo/obs-proxy-recorder.dll`
- OBS への配置（ユーザー単位）: `%ProgramData%\obs-studio\plugins\obs-proxy-recorder\bin\64bit\` に dll、`...\data\` に `data/` の中身
- 旧バージョン検証用 OBS はポータブル版を別フォルダに展開して使う（インストール済み 33.0.3 は触らない）

## 構成方針

- C++ (Qt6 Widgets) で設定ダイアログ、`obs-frontend-api` でツールメニュー登録とフロントエンドイベント購読。
- 同期トリガー: `OBS_FRONTEND_EVENT_RECORDING_STARTING/STOPPING`、配信同期は `STREAMING_*`。
- 追加出力は「同じ `video_t` / `audio_t` から自前の encoder + output を作る」。スケーリングはエンコーダー側
  (`obs_encoder_set_scaled_size` + `obs_encoder_set_gpu_scale_type`) を優先検討。
- フレーム一致の候補手段（未検証。最初の技術検証で決める）:
  1. エンコーダーグループ (OBS 31 以降の multitrack 用 API) で録画エンコーダーと開始フレームを揃える
  2. 録画出力の最初のパケット PTS を基準に、追加出力側で前後のフレームを落とす/揃える
  3. 停止時は録画出力の最終 PTS に合わせて追加出力を止める
- 設定は `obs_module_config_path()` 配下に JSON で保存。

## 作業ルール

- ユーザーは OBS の GUI 操作を担当。Claude はビルド・配置・ffprobe 検証まで自動で行う。
- コード整形は `.clang-format` (OBS 標準) に従う。
- コミットは機能単位。`master` には直接コミットしない。

## 判断メモ

- 2026-12-01: プラグイン名 `obs-proxy-recorder`、表示名 "Proxy & Sync Recorder for OBS"。website はメールのドメインから仮置き。
- 2026-12-01: テンプレート (obsproject/obs-plugintemplate) を取り込み、リモート名は `upstream`。
