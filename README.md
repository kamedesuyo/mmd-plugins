# mmd-plugins

MikuMikuDance (MMD v9.32 64bit 版) + MMEffect (v0.37 64bit 版) 向けのプラグイン詰め合わせパックです。  
**ZIP を 1 つ解凍して MMD フォルダに入れるだけ**で、高速化・自動バックアップ・コマ落とし・アニメ風お化け・キーフレーム／カメラ編集強化・メディア拡張をまとめて導入できます。

使わないプラグインは、MMD 上部の **`ﾌﾟﾗｸﾞｲﾝ(G)` → `プラグイン一覧…`** からチェックを外すだけでいつでもオフにできます。

## ダウンロード

👉 **[Releases ページから最新の ZIP をダウンロード](https://github.com/kamedesuyo/mmd-plugins/releases/latest)**

※迷ったら **`mmd-plugins-vX.X.X.zip`（全部入り）** をダウンロードしてください。

## 動作環境

- **MikuMikuDance v9.32 (64bit 版)**
- **MMEffect v0.37 (64bit 版)**（`MikuMikuDance.exe` と同じフォルダに MME の `d3d9.dll` がある環境）

## 導入方法（3 ステップ）

※導入前に、念のため既存の MMD フォルダ（特に `x64\d3d9.dll`）のバックアップをおすすめします。

1. Releases から **`mmd-plugins-vX.X.X.zip`** をダウンロードして解凍します。
2. 解凍した中身（`x64` フォルダ、`MMD_Plugins.ini`、`MMD_Turbo.ini`）を **`MikuMikuDance.exe` があるフォルダ** へそのままコピーします。  
   ※`MikuMikuDance.exe` と同じ階層にある **MME の `d3d9.dll` は上書きしないでください**（本パックの `d3d9.dll` は `x64\` フォルダの中に入ります）。
3. いつも通り `MikuMikuDance.exe` を起動します。メニューバーに **`ﾌﾟﾗｸﾞｲﾝ(G)`** が増えていれば導入完了です！

```text
MikuMikuDance_v932x64/
├─ MikuMikuDance.exe
├─ d3d9.dll                 ← MME の d3d9.dll（そのまま残す）
├─ MMD_Plugins.ini          ← プラグインローダー設定
├─ MMD_Turbo.ini            ← 高速化設定
└─ x64/
   ├─ d3d9.dll              ← mmd-plugin-loader 本体
   └─ plugins/              ← 各プラグイン（不要なものは削除 or メニューから無効化OK）
      ├─ mmd-turbo.dll
      ├─ mmd-frame-drop.dll
      ├─ mmd-animeblur.dll
      ├─ mmd-mediapipe.dll
      ├─ mmd-guard.dll
      ├─ mmd-exKeyframe.dll
      └─ mmd-exCamera.dll
```

## 入っているプラグイン一覧

| プラグイン | できること | MMD 内のメニュー場所 |
| :--- | :--- | :--- |
| **mmd-plugin-loader** | 複数プラグインを自動で共存・有効/無効切替する共通土台 | `ﾌﾟﾗｸﾞｲﾝ(G)` |
| **mmd-turbo** | PMM/PMX/VMD/エフェクトの読み込み・保存・描画を高速化（描画結果は変わりません） | 設定は `MMD_Turbo.ini` |
| **mmd-frame-drop** | 指定したモデルだけ 12fps / 8fps 等のコマ落とし（リミテッド風）にする | `ﾌﾟﾗｸﾞｲﾝ(G)` 配下 |
| **mmd-animeblur** | 指定したモデルの頂点にアニメ風の「お化け（スミア／残像変形）」をかける | `ﾌﾟﾗｸﾞｲﾝ(G)` 配下 |
| **mmd-exKeyframe** | Shift+ホイール横スクロール、別行/左右反転ペースト、拡張表情パネル、4面図など | `編集(D)` → `ExFrame` |
| **mmd-exCamera** | カメラ操作の元に戻す/やり直し、キーリンク修復、カメラまろやか処理 | `編集(D)` → `カメラ拡張` |
| **mmd-guard** | 自動バックアップ、未保存終了ガード、クラッシュ緊急保存、PMM/VMD 破損修復 | `ヘルプ(H)` → `バックアップ・保護 (MMD Guard)` |
| **mmd-mediapipe** | MP4/透過MOV 書き出し・音声変換・背景動画キャッシュ・リップシンク連携 | バックグラウンド連携 |

## 個別にオン／オフ・設定を変える方法

- **プラグイン単位のオン／オフ**: MMD 上部の **`ﾌﾟﾗｸﾞｲﾝ(G)` → `プラグイン一覧…`** からチェックを付け外しして、MMD を再起動します。
- **各プラグインの細かい設定**: 各メニューで項目を切り替えると設定ファイル（`.ini`）に自動保存されます。直接編集したい場合は `x64\plugins\`（`MMD_Turbo.ini` は MMD 直下）をメモ帳で開いて編集してください。

## アンインストール方法

MMD を終了し、コピーした以下のファイル・フォルダを削除するだけで完全に元の状態に戻ります（退避していた元の `x64\d3d9.dll` がある場合は戻してください）。

- `x64\d3d9.dll`
- `x64\plugins\` フォルダごと
- `MMD_Plugins.ini` / `MMD_Plugins.log`
- `MMD_Turbo.ini` / `MMD_TurboCache\` フォルダ

## 利用規約

- **動画・静止画・配信等での利用**: 許可します（クレジット表記・コンテンツツリー登録は任意ですが、していただけると嬉しいです）。
- **改造・改変**: 個人利用の範囲での改変は自由です。
- **再配布**: ビルド済みバイナリ（DLL・配布 ZIP）の無断再配布・自作発言は禁止します。紹介いただく際は本配布ページのリンクをご案内ください。ソースコード自体は MIT License で公開しています。
- **禁止事項**: 公序良俗に反する利用、他者への誹謗中傷、政治・宗教プロパガンダ目的での利用は禁止します。

## 免責事項

本プラグイン群の使用によって生じた損害・データ破損等について、作者は一切の責任を負いません。大切な作品データ（`.pmm` / `.emm` 等）は事前にバックアップを取った上でご利用ください。

## 連絡先・不具合報告

- 作者: **かめのこ**（https://x.com/Kamenoko_MMD ）
- 不具合報告の際は、お使いの MMD / MME のバージョン、併用しているプラグイン、再現手順を添えていただけると助かります。

---

## 開発者向けビルド方法

MinGW-w64 x64 (`g++` / `windres`) が PATH に通った環境で以下を実行します。

```powershell
# 全ビルド
.\build.ps1

# 全ビルド + オフライン単体テスト実行
.\build.ps1 -Test

# 配布用 ZIP 生成 (dist\mmd-plugins-v1.0.0.zip)
.\build.ps1 -Package -Version 1.0.0

# 単体プラグインのみビルド・テスト
.\build.ps1 -Target turbo -Test
```