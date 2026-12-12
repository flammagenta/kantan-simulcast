/*
かんたん同時配信 (Kantan Simulcast)
Copyright (C) 2026 Challenger
GPL-2.0-or-later (LICENSE を参照)
*/
#pragma once

#include <obs.h>

#include <string>
#include <vector>

// 横画面(OBS本体とは別のキャンバス)。シーンコレクションごとに1つ持ち、コレクションといっしょに保存される。
namespace kantan {

constexpr uint32_t H_WIDTH = 1920;
constexpr uint32_t H_HEIGHT = 1080;

// 横画面のキャンバス(強い参照を返す。使い終わったら obs_canvas_release)。まだ無ければ nullptr
obs_canvas_t *hcanvas_get();
// 横画面の映像(エンコーダーにつなぐ用)。無ければ nullptr
video_t *hcanvas_video();
// 横画面にいま出しているシーン(強い参照を返す。使い終わったら obs_source_release)。無ければ nullptr
obs_source_t *hcanvas_current_source();
// 横画面のシーンの名前の一覧(横画面が無ければ空)
std::vector<std::string> hcanvas_scene_names();
// 横画面のシーン(強い参照を返す。使い終わったら obs_source_release)。無ければ nullptr
obs_source_t *hcanvas_scene_source(const char *name);

void hcanvas_load();   // パネルを作る(モジュール読み込み時)
void hcanvas_unload(); // 片付け
void hcanvas_show_dock(); // 横画面パネルを見える状態にする

// 横画面がなくなる直前(シーンコレクションの切り替え・終了)に呼ばれる。配信を止めるのに使う
void hcanvas_set_cleanup_callback(void (*cb)(void *), void *data);

} // namespace kantan
