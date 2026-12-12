/*
かんたん同時配信 (Kantan Simulcast)
Copyright (C) 2026 Challenger
GPL-2.0-or-later (LICENSE を参照)
*/

// サイトごとの音。「送る画面」で選んだシーンの中で鳴っているソースを全部混ぜて、そのサイトだけに流す。
//
// しくみ:
//  1. 見えない部品(kantan_site_audio)を、そのサイト専用の描画(obs_view)の2番目の枠に入れる。
//     OBS の音の糸が毎回 audio_render を呼ぶので、シーンの中の音のソースを集めて控える。
//  2. そのすぐ後に、同じ糸で on_obs_audio が「今回の時刻」といっしょに呼ばれるので、時刻を合わせて混ぜ、列に入れる。
//  3. サイト専用の audio_t が列から1つずつ取り出し、エンコーダーへ渡す。
// 部品を「使用中」にするので、OBS本体で映していないシーンの音も動き、モニター(自分の耳)にも聞こえる。

#include "kantan.hpp"

#include <obs-module.h>
#include <plugin-support.h>
#include <media-io/audio-io.h>
#include <util/platform.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>

namespace kantan {

namespace {

const char *SOURCE_ID = "kantan_site_audio";
constexpr size_t MAX_QUEUE = 50; // 約1秒ぶん。ふだんは1つか2つしかたまらない

struct Block {
	uint64_t ts = 0;
	float data[MAX_AUDIO_CHANNELS][AUDIO_OUTPUT_FRAMES];
};

} // namespace

struct SiteAudio {
	obs_source_t *node = nullptr; // 見えない部品
	obs_view_t *view = nullptr;
	audio_t *obsAudio = nullptr; // つないでいる OBS の音
	audio_t *out = nullptr;      // このサイト専用の音
	uint32_t rate = 0;
	size_t channels = 0;

	std::mutex childMutex;
	std::vector<obs_source_t *> children; // シーンと、OBS全体のデスクトップ音声・マイク。参照を持つ

	// ここは OBS の音の糸だけが触る
	std::vector<Block> heard;
	size_t heardCount = 0;

	std::mutex queueMutex;
	std::deque<Block> queue;
};

namespace {

std::vector<obs_source_t *> child_refs(SiteAudio *a)
{
	std::lock_guard<std::mutex> lock(a->childMutex);
	std::vector<obs_source_t *> v;
	for (obs_source_t *s : a->children)
		if (obs_source_t *ref = obs_source_get_ref(s))
			v.push_back(ref);
	return v;
}

// シーンの中の、いま見えている音のソースを集める(同じソースは1回だけ)
void collect(obs_source_t *, obs_source_t *s, void *param)
{
	auto *found = static_cast<std::vector<obs_source_t *> *>(param);
	const uint32_t flags = obs_source_get_output_flags(s);
	if ((flags & OBS_SOURCE_AUDIO) && !(flags & OBS_SOURCE_COMPOSITE)) {
		if (std::find(found->begin(), found->end(), s) == found->end())
			if (obs_source_t *ref = obs_source_get_ref(s))
				found->push_back(ref);
		return;
	}
	obs_source_enum_active_sources(s, collect, param);
}

// シーンと、「設定→音声」のデスクトップ音声・マイク(どのシーンでも鳴る音)。強い参照で返す
std::vector<obs_source_t *> with_global_audio(obs_source_t *scene)
{
	std::vector<obs_source_t *> v;
	v.push_back(obs_source_get_ref(scene));
	for (uint32_t ch = 1; ch <= 6; ch++)
		v.push_back(obs_get_output_source(ch));
	v.erase(std::remove(v.begin(), v.end(), nullptr), v.end());
	return v;
}

bool node_audio_render(void *data, uint64_t *, struct obs_source_audio_mix *, uint32_t, size_t channels, size_t)
{
	auto *a = static_cast<SiteAudio *>(data);
	a->heardCount = 0;

	std::vector<obs_source_t *> found;
	for (obs_source_t *c : child_refs(a)) {
		collect(nullptr, c, &found);
		obs_source_release(c);
	}
	for (obs_source_t *s : found) {
		const uint32_t tracks = obs_source_get_audio_mixers(s);
		const uint64_t ts = obs_source_audio_pending(s) ? 0 : obs_source_get_audio_timestamp(s);
		if (ts && tracks) {
			// どのトラックに出していても流す(中身はどのトラックも同じなので、最初の1つだけ使う)
			size_t track = 0;
			while (track < MAX_AUDIO_MIXES - 1 && !(tracks & (1u << track)))
				track++;
			struct obs_source_audio_mix mix;
			obs_source_get_audio_mix(s, &mix);
			if (mix.output[track].data[0]) {
				if (a->heard.size() <= a->heardCount)
					a->heard.emplace_back();
				Block &b = a->heard[a->heardCount++];
				b.ts = ts;
				for (size_t ch = 0; ch < channels && ch < MAX_AUDIO_CHANNELS; ch++)
					memcpy(b.data[ch], mix.output[track].data[ch], sizeof(b.data[ch]));
			}
		}
		obs_source_release(s);
	}
	return false; // この部品そのものは音を出さない
}

void node_enum(void *data, obs_source_enum_proc_t cb, void *param)
{
	auto *a = static_cast<SiteAudio *>(data);
	for (obs_source_t *c : child_refs(a)) {
		cb(a->node, c, param);
		obs_source_release(c);
	}
}

// OBS の音が1回ぶんできた時(node_audio_render のすぐ後、同じ糸)
void on_obs_audio(void *param, size_t mix, struct audio_data *data)
{
	if (mix != 0)
		return; // ほかのトラックは、OBS に音を作ってもらうためにつないでいるだけ
	auto *a = static_cast<SiteAudio *>(param);
	Block out;
	out.ts = data->timestamp;
	memset(out.data, 0, sizeof(out.data));
	const uint64_t end = out.ts + audio_frames_to_ns(a->rate, AUDIO_OUTPUT_FRAMES);
	for (size_t i = 0; i < a->heardCount; i++) {
		const Block &b = a->heard[i];
		if (b.ts < out.ts || b.ts >= end)
			continue;
		const size_t from = (size_t)ns_to_audio_frames(a->rate, b.ts - out.ts);
		for (size_t ch = 0; ch < a->channels; ch++)
			for (size_t n = from; n < AUDIO_OUTPUT_FRAMES; n++)
				out.data[ch][n] += b.data[ch][n - from];
	}
	a->heardCount = 0;

	std::lock_guard<std::mutex> lock(a->queueMutex);
	if (a->queue.size() >= MAX_QUEUE)
		a->queue.pop_front();
	a->queue.push_back(out);
}

// サイト専用の audio_t が、次の1回ぶんを取りに来た時
bool next_block(void *param, uint64_t, uint64_t, uint64_t *out_ts, uint32_t, struct audio_output_data *mixes)
{
	auto *a = static_cast<SiteAudio *>(param);
	std::lock_guard<std::mutex> lock(a->queueMutex);
	if (a->queue.empty())
		return false;
	const Block &b = a->queue.front();
	for (size_t ch = 0; ch < a->channels; ch++)
		memcpy(mixes[0].data[ch], b.data[ch], sizeof(b.data[ch]));
	*out_ts = b.ts;
	a->queue.pop_front();
	return true;
}

void close_output(SiteAudio *a)
{
	if (!a->out)
		return;
	// 配信を止めた直後は、エンコーダーがまだつながっていることがある。外れるのを待ってから片付ける
	for (int i = 0; i < 300 && audio_output_active(a->out); i++)
		os_sleep_ms(10);
	if (audio_output_active(a->out)) {
		obs_log(LOG_WARNING, "site audio is still in use; left open");
		return;
	}
	audio_output_close(a->out);
	a->out = nullptr;
}

} // namespace

void site_audio_register()
{
	struct obs_source_info info = {};
	info.id = SOURCE_ID;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_COMPOSITE | OBS_SOURCE_CAP_DISABLED | OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_name = [](void *) { return "かんたん同時配信 (音)"; };
	info.create = [](obs_data_t *settings, obs_source_t *) -> void * {
		return reinterpret_cast<void *>((uintptr_t)obs_data_get_int(settings, "owner"));
	};
	info.destroy = [](void *) {};
	info.audio_render = node_audio_render;
	info.enum_active_sources = node_enum;
	obs_register_source(&info);
}

SiteAudio *site_audio_create()
{
	return new SiteAudio;
}

audio_t *site_audio_start(SiteAudio *a, obs_view_t *view, const char *name)
{
	site_audio_stop(a);
	audio_t *obsAudio = obs_get_audio();
	const struct audio_output_info *now = obsAudio ? audio_output_get_info(obsAudio) : nullptr;
	if (!now)
		return nullptr;

	// OBS の音の設定が変わっていたら、作り直す
	if (a->out && (a->rate != now->samples_per_sec || a->channels != get_audio_channels(now->speakers)))
		close_output(a);
	a->rate = now->samples_per_sec;
	a->channels = get_audio_channels(now->speakers);
	if (!a->out) {
		struct audio_output_info info = {};
		info.name = name;
		info.samples_per_sec = now->samples_per_sec;
		info.format = AUDIO_FORMAT_FLOAT_PLANAR;
		info.speakers = now->speakers;
		info.input_callback = next_block;
		info.input_param = a;
		if (audio_output_open(&a->out, &info) != AUDIO_OUTPUT_SUCCESS) {
			a->out = nullptr;
			return nullptr;
		}
	}

	obs_data_t *settings = obs_data_create();
	obs_data_set_int(settings, "owner", (long long)reinterpret_cast<uintptr_t>(a));
	a->node = obs_source_create_private(SOURCE_ID, name, settings);
	obs_data_release(settings);
	if (!a->node)
		return nullptr;
	a->view = view;
	obs_view_set_source(view, 1, a->node);
	obs_source_inc_active(a->node);

	a->obsAudio = obsAudio;
	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++)
		audio_output_connect(obsAudio, i, nullptr, on_obs_audio, a);
	return a->out;
}

std::vector<obs_source_t *> site_audio_sources(obs_source_t *scene)
{
	std::vector<obs_source_t *> found;
	for (obs_source_t *s : with_global_audio(scene)) {
		collect(nullptr, s, &found);
		obs_source_release(s);
	}
	std::vector<obs_source_t *> on;
	for (obs_source_t *s : found) {
		if (obs_source_audio_active(s)) // 音を使わない設定のソース(ブラウザなど)は出さない
			on.push_back(s);
		else
			obs_source_release(s);
	}
	return on;
}

void site_audio_set_scene(SiteAudio *a, obs_source_t *scene)
{
	if (!a->node)
		return;
	std::vector<obs_source_t *> want;
	if (scene)
		want = with_global_audio(scene);

	std::vector<obs_source_t *> added, removed;
	{
		std::lock_guard<std::mutex> lock(a->childMutex);
		for (obs_source_t *s : want)
			if (std::find(a->children.begin(), a->children.end(), s) == a->children.end())
				added.push_back(s);
		for (obs_source_t *s : a->children)
			if (std::find(want.begin(), want.end(), s) == want.end())
				removed.push_back(s);
	}
	if (added.empty() && removed.empty()) {
		for (obs_source_t *s : want)
			obs_source_release(s);
		return;
	}
	// 先に新しい方を「使用中」にしてから前の方を外す(両方にあるソースの音が途切れない)
	for (obs_source_t *s : added)
		obs_source_add_active_child(a->node, s);
	std::vector<obs_source_t *> old;
	{
		std::lock_guard<std::mutex> lock(a->childMutex);
		old.swap(a->children);
		a->children = want; // 参照ごと渡す
	}
	for (obs_source_t *s : removed)
		obs_source_remove_active_child(a->node, s);
	for (obs_source_t *s : old)
		obs_source_release(s);
}

void site_audio_stop(SiteAudio *a)
{
	if (!a->node)
		return;
	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++)
		audio_output_disconnect(a->obsAudio, i, on_obs_audio, a);
	a->obsAudio = nullptr;
	site_audio_set_scene(a, nullptr);
	obs_view_set_source(a->view, 1, nullptr);
	a->view = nullptr;
	obs_source_dec_active(a->node);
	obs_source_release(a->node);
	a->node = nullptr;
	std::lock_guard<std::mutex> lock(a->queueMutex);
	a->queue.clear();
}

void site_audio_destroy(SiteAudio *a)
{
	if (!a)
		return;
	site_audio_stop(a);
	os_sleep_ms(50); // 止める直前の1回ぶんを、OBS の音の糸がまだ処理していることがある
	close_output(a);
	if (!a->out)
		delete a;
}

} // namespace kantan
