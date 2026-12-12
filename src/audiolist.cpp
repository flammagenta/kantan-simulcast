/*
かんたん同時配信 (Kantan Simulcast)
Copyright (C) 2026 Challenger
GPL-2.0-or-later (LICENSE を参照)
*/

// 「画質」の下の音の一覧。選んだ画面で鳴るソースを1行ずつ出す(ミュート・名前・メーター・音量)。
// 音量とミュートはソースそのものの設定なので、OBS の音声ミキサーと同じ物を動かしている。

#include "audiolist.hpp"
#include "kantan.hpp"

#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QSignalBlocker>
#include <QSlider>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <atomic>
#include <cmath>

namespace kantan {

namespace {

constexpr float FLOOR_DB = -60.0f;
constexpr int SLIDER_MAX = 1000;

// 音の大きさの帯(緑 → 黄 → 赤。OBS のミキサーと同じ -20dB と -9dB で色が変わる)
class Meter : public QWidget {
public:
	Meter()
	{
		setFixedHeight(5);
		setMinimumWidth(40);
	}
	void set_db(float db)
	{
		// 上がる時はすぐ、下がる時はゆっくり
		const float next = std::max(std::max(db, FLOOR_DB), shown - 1.5f);
		if (next == shown)
			return;
		shown = next;
		update();
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.fillRect(rect(), QColor(60, 60, 60));
		auto x = [this](float db) { return (int)(width() * (db - FLOOR_DB) / -FLOOR_DB); };
		const int end = x(std::min(shown, 0.0f)), yellow = x(-20.0f), red = x(-9.0f);
		p.fillRect(0, 0, std::min(end, yellow), height(), QColor(76, 200, 76));
		if (end > yellow)
			p.fillRect(yellow, 0, std::min(end, red) - yellow, height(), QColor(220, 200, 60));
		if (end > red)
			p.fillRect(red, 0, end - red, height(), QColor(230, 70, 60));
	}

private:
	float shown = FLOOR_DB;
};

// ページをスクロールした時に、音量が動かないようにする
class VolumeSlider : public QSlider {
public:
	VolumeSlider() : QSlider(Qt::Horizontal) {}

protected:
	void wheelEvent(QWheelEvent *e) override { e->ignore(); }
};

} // namespace

struct AudioList::Row {
	QWidget *box = nullptr;
	QToolButton *mute = nullptr;
	Meter *meter = nullptr;
	QSlider *slider = nullptr;
	QLabel *db = nullptr;
	obs_weak_source_t *source = nullptr; // 強い参照は持たない(OBSがソースを片付けるのを邪魔しない)
	obs_fader_t *fader = nullptr;
	obs_volmeter_t *volmeter = nullptr;
	std::atomic<float> peak{FLOOR_DB};

	// OBS の音の糸から呼ばれる
	static void on_levels(void *param, const float *, const float peak[MAX_AUDIO_CHANNELS], const float *)
	{
		float top = FLOOR_DB;
		for (int i = 0; i < MAX_AUDIO_CHANNELS; i++)
			if (std::isfinite(peak[i]))
				top = std::max(top, peak[i]);
		static_cast<Row *>(param)->peak = top;
	}

	~Row()
	{
		obs_volmeter_remove_callback(volmeter, on_levels, this);
		obs_volmeter_destroy(volmeter);
		obs_fader_destroy(fader);
		obs_weak_source_release(source);
		delete box;
	}
};

AudioList::AudioList(std::function<obs_source_t *()> scene) : getScene(std::move(scene))
{
	rowsBox = new QVBoxLayout(this);
	rowsBox->setContentsMargins(0, 0, 0, 0);
	rowsBox->setSpacing(6);
	empty = new QLabel("この画面には、音の出るソースがありません");
	empty->setWordWrap(true);
	rowsBox->addWidget(empty);

	timer.setInterval(50);
	connect(&timer, &QTimer::timeout, [this]() {
		if (++ticks % 10 == 0)
			refresh();
		for (auto &r : rows)
			update_row(*r);
	});
}

AudioList::~AudioList()
{
	clear();
}

void AudioList::clear()
{
	rows.clear();
	signature.clear();
	empty->show();
}

void AudioList::showEvent(QShowEvent *e)
{
	QWidget::showEvent(e);
	refresh();
	timer.start();
}

void AudioList::hideEvent(QHideEvent *e)
{
	timer.stop();
	QWidget::hideEvent(e);
}

void AudioList::refresh()
{
	if (!isVisible())
		return;
	obs_source_t *scene = getScene();
	std::vector<obs_source_t *> found = scene ? site_audio_sources(scene) : std::vector<obs_source_t *>();
	obs_source_release(scene);

	std::string now;
	for (obs_source_t *s : found)
		now += std::string(obs_source_get_uuid(s)) + obs_source_get_name(s) + "\n";
	if (now != signature) {
		rows.clear();
		for (obs_source_t *s : found)
			add_row(s);
		empty->setVisible(found.empty());
		signature = now;
	}
	for (obs_source_t *s : found)
		obs_source_release(s);
}

void AudioList::add_row(obs_source_t *source)
{
	auto row = std::make_unique<Row>();
	Row *r = row.get();
	r->source = obs_source_get_weak_source(source);
	r->fader = obs_fader_create(OBS_FADER_LOG);
	obs_fader_attach_source(r->fader, source);
	r->volmeter = obs_volmeter_create(OBS_FADER_LOG);
	obs_volmeter_add_callback(r->volmeter, Row::on_levels, r);
	obs_volmeter_attach_source(r->volmeter, source);

	r->box = new QWidget;
	auto *line = new QHBoxLayout(r->box);
	line->setContentsMargins(0, 0, 0, 0);
	line->setSpacing(6);
	r->mute = new QToolButton;
	r->mute->setCheckable(true);
	r->mute->setToolTip("押すとミュート / もう一度押すと戻す");
	const QString full = QString::fromUtf8(obs_source_get_name(source));
	auto *name = new QLabel;
	name->setFixedWidth(90);
	name->setText(name->fontMetrics().elidedText(full, Qt::ElideRight, 88));
	name->setToolTip(full);
	r->meter = new Meter;
	r->slider = new VolumeSlider;
	r->slider->setRange(0, SLIDER_MAX);
	r->slider->setMinimumWidth(40);
	auto *middle = new QVBoxLayout;
	middle->setSpacing(2);
	middle->addWidget(r->meter);
	middle->addWidget(r->slider);
	r->db = new QLabel;
	r->db->setFixedWidth(58);
	r->db->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
	line->addWidget(r->mute);
	line->addWidget(name);
	line->addLayout(middle, 1);
	line->addWidget(r->db);

	connect(r->mute, &QToolButton::clicked, [r](bool on) {
		if (obs_source_t *s = obs_weak_source_get_source(r->source)) {
			obs_source_set_muted(s, on);
			obs_source_release(s);
		}
	});
	connect(r->slider, &QSlider::valueChanged,
		[r](int v) { obs_fader_set_deflection(r->fader, (float)v / SLIDER_MAX); });

	rowsBox->addWidget(r->box);
	update_row(*r);
	rows.push_back(std::move(row));
}

// OBS のミキサーで変えた時も、同じ値になるように合わせる
void AudioList::update_row(Row &r)
{
	obs_source_t *s = obs_weak_source_get_source(r.source);
	if (!s)
		return;
	const bool muted = obs_source_muted(s);
	obs_source_release(s);
	r.mute->setChecked(muted);
	r.mute->setText(muted ? "🔇" : "🔊");
	if (!r.slider->isSliderDown()) {
		QSignalBlocker block(r.slider);
		r.slider->setValue((int)std::lround(obs_fader_get_deflection(r.fader) * SLIDER_MAX));
	}
	const float db = obs_fader_get_db(r.fader);
	r.db->setText(muted ? "ミュート" : std::isfinite(db) ? QString("%1 dB").arg(db, 0, 'f', 1) : "-∞ dB");
	r.meter->set_db(r.peak.exchange(FLOOR_DB));
}

} // namespace kantan
