# かんたん同時配信 (Kantan Simulcast)

OBS Studio から、YouTube(横・縦)・Twitch・TikTok LIVE などへ **同時に配信** するための OBS プラグインです。
配信の設定は、すべて OBS の中でできます。

> 試作版です。動作を確かめているのは Windows 版の OBS Studio 33 だけです。

## できること

- **「かんたん同時配信」パネル**
  - サイトごとのタブ(YouTube 横・YouTube 縦・Twitch・TikTok LIVE・その他)
  - タブごとに、サーバーURL・ストリームキー(ふだんは隠す)・送る画面・画質(kbps)を設定
  - 送る画面は「OBSの画面」「横画面」(どちらも、いま映しているもの)のほか、シーンを1つ選ぶこともできます。
    シーンを選ぶと、OBS で何を映していてもそのシーンを送るので、たとえば TikTok と YouTube 縦に別々の画面を送れます
  - TikTok LIVE のタブには、キーを出すための「TikTok のページを開く」ボタンがあります(キーは、ふつうは次からも同じです)。「配信開始」の時にもページを開き、そこで「LIVEを開始」を押します(オフにもできます)
  - 音も、「送る画面」で選んだシーンの音だけがそのサイトへ流れます(OBS の「設定→音声」のデスクトップ音声・マイクは、どのサイトにも流れます)。
    「画質」の下に、鳴る音の一覧(メーター・音量・ミュート)が出ます。音量とミュートは OBS の音声ミキサーと共通です
  - 「配信開始」1回で、チェックしたサイトへ全部同時に配信。OBS 本体の「配信開始」とは別に動きます
  - つながらないサイトがあっても、ほかのサイトは止まりません
- **「横画面」パネル**(OBS 31 からのキャンバスの仕組みを使った、横専用の画面 1920×1080)
  - 横のシーンを作り、OBS のシーンを丸ごと入れたり、カメラやゲーム画面などのソースを入れたりできます
  - プレビューでドラッグして移動、四すみで拡大縮小(Shift で縦横比を自由に)、右クリックで「画面いっぱいに合わせる」など
  - ソースの一覧はドラッグで並び替えられます(上ほど手前)
  - 横画面とそのシーンは、OBS のシーンコレクションといっしょに保存されます
- 映像はサイトごとに別々に作ります(NVIDIA → AMD → Intel → CPU の順に、使えるエンコーダーを選びます)

## 入れ方(Windows)

配布用の zip の場合: OBS を閉じてから、zip の中の「インストール.bat」をダブルクリックします。

自分でビルドした場合:

1. OBS を閉じます
2. ビルドした `kantan-simulcast.dll` を `C:\ProgramData\obs-studio\plugins\kantan-simulcast\bin\64bit\` に、
   `data` フォルダの中身を `C:\ProgramData\obs-studio\plugins\kantan-simulcast\data\` に置きます
3. OBS を開くと「かんたん同時配信」と「横画面(かんたん同時配信)」のパネルが出ます(出ない時は「ドック」メニューから)

## ビルド(Windows)

[obs-plugintemplate](https://github.com/obsproject/obs-plugintemplate) をもとにしています。必要なもの: Visual Studio 2022(C++)、CMake 3.28 以上。

```
cmake --preset windows-x64
cmake --build build_x64 --config RelWithDebInfo
```

OBS のソース・obs-deps・Qt6 は、最初の `cmake --preset` で自動でダウンロードされます(`buildspec.json` の版)。

## ライセンス

GPL-2.0-or-later(`LICENSE` を参照)。OBS Studio のプラグインなので、OBS Studio と同じ GPL です。
このプラグインは OBS Project とは関係のない、独自のものです。

---

## English (short)

Kantan Simulcast is an OBS Studio plugin that streams to several platforms at once (YouTube landscape/portrait, Twitch, TikTok LIVE, custom RTMP), each with its own encoder. It also adds a separate 1920×1080 "horizontal canvas" with its own scenes, preview and editing, saved with the scene collection (OBS 31+ canvas API). Prototype; tested on Windows / OBS 33 only. Licensed under GPL-2.0-or-later. Not affiliated with the OBS Project.
