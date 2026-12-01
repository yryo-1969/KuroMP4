# KuroMP4（MP4背景動画・MP4出力プラグイン）

MikuMikuDance の背景動画（「背景AVI」）に、`.mp4` などの動画を**変換なしでそのまま**使えるようにする MMDPlugin 用プラグインです。

MMD の背景動画は本来 `.avi` しか読み込めません。そのため、これまでは MP4 を AVI に変換する必要がありました。長い動画を変換すると、ファイルが大きくなりすぎて途中で止まったり、画質を落とす必要があったりします。KuroMP4 を入れると、MP4 を MMD の画面にドラッグ＆ドロップするだけで、元の画質のまま背景に表示できます。

- 変換・待ち時間なし。元の動画の画質のまま
- 再生、フレーム移動、AVI出力でも背景が正しく映ります
- 背景にMP4を入れたまま `.pmm` を保存して、開き直しても背景が戻ります
- **MP4 で直接書き出せます**（v1.1.0〜）。いつもの「AVIファイルに出力」でコーデックに「KuroMP4出力」を選ぶだけで、音声つきの MP4（H.264＋AAC）ができます

対応している形式: `.mp4` `.m4v` `.mov` `.mkv` `.webm` `.wmv`
（Windows に入っているデコーダーで読み込みます。H.264 の MP4 はそのまま読めます。HEVC(H.265)・VP9・AV1 などは、Microsoft Store の拡張機能が入っていないと読めない場合があります）

## 動作環境

- Windows 10 / 11（64bit）
- MikuMikuDance 9.32 x64（作者の環境で動作確認）
- MMDPlugin（oigami 様作）が導入済みであること（MME を MMDPlugin 経由で使っている環境ならそのままでOKです）

## ダウンロードと導入

1. [Releases](../../releases) から最新の `KuroMP4_vX.X.X.zip` をダウンロードして展開します。
2. MMD のフォルダの中の `plugin` フォルダに、`KuroMP4` フォルダごと入れます。
   ```
   MikuMikuDance_v932x64\
     MikuMikuDance.exe
     MMDPlugin.dll
     d3d9.dll
     plugin\
       KuroMP4\
         KuroMP4.dll   ← これ
   ```
3. MMD を起動し直します（起動中のMMDには反映されません）。

## 使い方

- **MP4 ファイルを MMD の画面にドラッグ＆ドロップ**するだけです。背景動画として読み込まれます。
- 表示のオン・オフは、いつもどおり「背景(B)」メニューの「背景AVI表示」で切り替えられます。
- 音声は読み込まれません。音を合わせたいときは、今までどおり `.wav` を「音声の読み込み」で別に読み込んでください。

## MP4 で書き出す（KuroMP4出力）

**かんたんな方法（v1.2.0〜）**: 「ファイル」→「**MP4ファイルに出力(KuroMP4)**」、またはメニューバーの「**KuroMP4**」→「MP4ファイルに出力」。

1. 保存する MP4 の名前を決めます（保存画面は MP4 用になっています）。
2. 「AVI出力設定」が開きます。コーデックは自動で「KuroMP4出力 (MP4 H.264)」になっているので、録画フレームなどを決めて OK。
3. 書き出しが終わると、選んだ名前の MP4（映像 H.264＋音声 AAC）ができます。

**AVI出力から使う方法**: 「ファイル」→「AVIファイルに出力」で名前（`○○.avi`）を決め、「ビデオ圧縮コーデック」で **「KuroMP4出力 (MP4 H.264)」** を選んで OK。同じ場所に **`○○.mp4`** ができます。

- 音声は「WAVEも出力する」にチェックが入っていれば入ります。
- 書き出し中に MMD が作る小さいダミーの AVI（中身は音声だけ）は、MP4 ができたら自動で消えます。
- 「KuroMP4」メニューの「MP4出力の設定 (KuroMP4.ini) を開く」で、設定ファイルをメモ帳で開けます。

- 画質の初期値は 1920x1080 で 80Mbps（ほぼ劣化なし）。解像度に合わせて自動で増減します（上限 240Mbps）。4K でも書き出せます。
- NVIDIA などの GPU エンコーダが使えるときは自動で使います（速い）。使えないときは Windows 標準のソフトエンコーダで書き出します。
- AVI の「約44GBで止まる」問題がなく、ファイルもずっと小さくなります（1080p・10分でおよそ6GB）。
- 設定は `plugin\KuroMP4\KuroMP4.ini`（初回の書き出しで自動で作られます）で変えられます。

  | 項目 | 初期値 | 内容 |
  |---|---|---|
  | `Bitrate1080p` | 80 | 1920x1080 のときのビットレート（Mbps） |
  | `MaxBitrate` | 240 | ビットレートの上限（Mbps） |
  | `Hardware` | 1 | 1 = GPU エンコーダを使う、0 = いつもソフト |
  | `AudioKbps` | 192 | 音声のビットレート（96 / 128 / 160 / 192） |
  | `DeleteAvi` | 1 | 1 = ダミー AVI を消す、0 = 残す |
  | `KeyframeSeconds` | 1 | キーフレームの間隔（秒） |

- 「KuroMP4出力」は、MMD の起動時に KuroMP4 が自動でコーデック一覧に登録します（今のユーザーだけに登録。管理者権限は不要）。KuroMP4 を消したあと一覧に残っていたら、レジストリの `HKEY_CURRENT_USER\Software\Classes\CLSID\{EE61475B-68BA-4B50-9F0D-2F5B1333A06A}` と `HKEY_CURRENT_USER\Software\Classes\DirectShow\MediaObjects\EE61475B-68BA-4B50-9F0D-2F5B1333A06A`（と `…\MediaObjects\Categories\33D9A760-90C8-11D0-BD43-00A0C911CE86\` の中の同じ名前のキー）を消してください。

## 注意事項

- 「背景AVIファイル読込」のファイル選択画面には、MP4 が表示されません。ドラッグ＆ドロップで読み込んでください。
- MP4 を背景にした `.pmm` は、背景のパスが `動画名.mp4.avi` という名前で保存されます。開き直すときは KuroMP4 が入った MMD で開いてください。KuroMP4 が入っていない MMD で開くと、背景だけ読み込めません（モデルやモーションは普通に読み込まれます）。
- 前後に少しずつ動かすのはすぐですが、離れたフレームへ一気に移動すると、表示まで1秒くらいかかることがあります（動画の圧縮の仕組み上の都合です）。
- プラグインのフォルダに `KuroMP4.log`（動作ログ）ができます。MMD を起動するたびに中身がリセットされます。

個人が趣味で作った非公式ツールです。公式の MMD 関連ソフトではありません。このツールを使ったことによって生じたいかなる損害についても、作者は責任を負いかねます。すべて自己責任でお試しください。

署名なしの個人開発 DLL のため、ウイルス対策ソフトに誤検知されることがあります。気になる場合は使用を見送ってください。

## しくみ（開発者向け）

**MP4 出力**: MMD 9.32 は AVI 出力を DirectShow で行います（映像 → 選んだ圧縮コーデック → AVI Mux → File Writer）。KuroMP4 はビデオ圧縮 DMO（`IMediaObject`）「KuroMP4出力」を HKCU に登録し、MMD から渡される RGB の絵を NV12（BT.709）に変換して Media Foundation の `IMFSinkWriter` で H.264 の MP4 にします。AVI Mux には 16 バイトのダミーの絵だけを渡します。出力先は `ICaptureGraphBuilder2::SetOutputFileName` を横取りして知ります。書き出し後、AVI が閉じられたら中の音声（PCM）を取り出し、H.264 はそのままコピー＋音声は AAC にして最終の MP4 を作ります（`src/KuroEnc.cpp`）。

**背景動画**: MikuMikuDance.exe が使う AVIFile API（`AVIFileOpenW` / `AVIStreamGetFrame` など）をインポートテーブルで横取りします。動画ファイルのときだけ Media Foundation（`IMFSourceReader`）でデコードして、AVI のふりをして1枚ずつ MMD に渡します。ふつうの AVI はそのまま本来の処理に流します。

ドラッグ＆ドロップのときは、`DragQueryFile` で `x.mp4` を `x.mp4.avi` に見せて、MMD に背景AVIとして扱わせます。そのあと、ファイルの存在確認（`_wsopen_s` など）や読み込みのときに、本物の `x.mp4` へつなぎ直します。

### ビルド

Visual Studio 2022 Build Tools（C++）が必要です。

```
build.bat
```

`KuroMP4.dll` ができます（`/MT` 静的リンクなので、ランタイムの追加インストールは不要です）。

## ライセンス

MIT License（[LICENSE](LICENSE)）。使用しているもの（`src/mmd_plugin.h`）については [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) をご覧ください。

関連ツール: MP4 を AVI＋WAV に変換する [MMDトランスフォーム](https://github.com/yryo-1969/mmd_transform)
