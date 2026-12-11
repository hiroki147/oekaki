# Oekaki (EX-word DATAPLUS 6 / SH4A)

EX-word DATAPLUS 上でタッチして描けるお絵かきアプリです。
CASIO EX-word DATAPLUS 5/6/7 向けの exword-template をそのまま使っています。

## タッチの仕組み

純正OSがタッチ処理で更新している RAM を読むだけです。ADC や I2C は直接触りません。

- `0x8C026A70` … X (生値、16bit)
- `0x8C026A72` … Y (生値、16bit)
- `0xA405011C` (PFC_PRCR) … `0x1114` = 離れている / `0x1914` = タッチ中

ペン判定は PRCR の bit11 だけを見ます。座標の変化などは使いません。
生値は実測で 0..約3000 まで動くため、アプリ内では 1/10 (`RAW_DIV`) にしてから
キャリブレーションしています。生値は画面座標ではないため、初回起動時に
**タッチ補正(キャリブレーション)UI** が開きます。
画面の四隅の十字を順番に押すと、生値 → 画面座標の変換(軸の入れ替え・反転・スケール)を
自動で作り、中央の十字で誤差を確認してから描画に移ります。

補正結果は `_USER\OEKAKI.CAL` に保存され、次回からは自動で読み込まれます。
補正中に指が大きく動いた場合はその隅を取り直します。

## 操作

| 入力 | 動作 |
| --- | --- |
| タッチ | 描く |
| ENTER | 色を切り替え (白→黒→赤→緑→青→黄→シアン→マゼンタ) |
| UP / DOWN | 筆の太さ (1〜16) |
| LEFT | アンドゥ (直前のストロークを戻す) |
| RIGHT | キャンバスを BMP 保存 (`_USER\OEKAKI.BMP`) |
| C | 全消去 |
| R | タッチ補正をやり直す |
| BACK / POWER | 終了 |

画面下 2 行はステータスバーです。描画領域はその上までです。
保存される BMP はステータスバーを除いたキャンバス部分 (528 x 296) です。

## ビルド

`DEVKITSH4` と `DEVKITPRO` を設定してから:

```sh
make
```

`build/ja/OEKAK/` と `build/cn/OEKAK/` に `oekaki.d01` などができます。
実機へのインストールは libexword の `dict install OEKAK` を使います。

```sh
make install   # ~/.local/share/exword へコピー
```

## 参考

- [TheRainbowPhoenix/libdataplus-ex](https://github.com/TheRainbowPhoenix/libdataplus-ex)
  … タッチ処理の実装を参考にしています（一部を少し改造して使用）。
- oswatch (EX-word DATAPLUS のタッチ状態モニタ) … タッチ座標を読む部分のベースにしています。

## メモ

- アンドゥ用の 1 面バッファとして外部 RAM の `0x8C800000` を使っています
  (oswatch のログ保存と同じ場所)。DP6 (C406) を想定しています。
- スクリーンショットやデバッグログは出しません。終了は BACK / POWER です。
- ベースは GPL-2.0 の [Gnuboy EX](https://github.com/brijohn/gnuboy-ex) / exword-template です。
  ライセンスは `COPYING` を参照してください。
