/*
かんたん同時配信 (Kantan Simulcast)
Copyright (C) 2026 Challenger

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

// 試作 0.3: 複数のサイトへ、サイトごとに「OBSの画面」か「横画面」(hcanvas.cpp)を選んで、OBS から直接配信する。
// 仕組み(サイトごと): 選んだ画面の映像 → そのサイト専用のエンコーダー → rtmp 出力。
// OBS 本体の配信とは別に動くので、本体の「配信開始」と同時に使える。

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>
#include "audiolist.hpp"
#include "kantan.hpp"
#include <util/platform.h>

#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QUrl>
#include <QSignalBlocker>
#include <QDockWidget>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QToolButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QWidget>

#include <functional>
#include <string>
#include <vector>

namespace {

const char *pick_video_encoder()
{
	// 速い順に、入っているものを使う(NVIDIA → AMD → Intel → CPU)
	static const char *ids[] = {"obs_nvenc_h264_tex", "jim_nvenc", "h264_texture_amf", "obs_qsv11_v2", "obs_x264"};
	for (const char *want : ids) {
		const char *id = nullptr;
		for (size_t i = 0; obs_enum_encoder_types(i, &id); i++) {
			if (strcmp(id, want) == 0)
				return want;
		}
	}
	return "obs_x264";
}

// 送る画面
enum Screen { SCREEN_MAIN = 0, SCREEN_HORIZONTAL = 1 };
const char *SCREEN_LABELS[] = {"OBSの画面", "横画面"};

// 「送る画面」の選び方(コンボの裏に持つ文字): "main" = OBSの画面(いま映しているもの)、"h" = 横画面(いま映しているもの)、
// "v:シーン名" = OBSのそのシーンだけ(縦)、"hs:シーン名" = 横画面のそのシーンだけ(横)。シーンを選ぶと、OBSで何を映していても、そのシーンを送る
const char *KEY_MAIN = "main";
const char *KEY_H = "h";
bool key_is_horizontal(const QString &k) { return k == KEY_H || k.startsWith("hs:"); }
QString key_of_screen(int z) { return z == SCREEN_HORIZONTAL ? KEY_H : KEY_MAIN; }

// 開く直前に中身を作り直せるプルダウン(シーンが増えたり名前が変わったりしても、開けば今の一覧になる)
class SceneCombo : public QComboBox {
public:
	std::function<void()> beforePopup;
	void showPopup() override
	{
		if (beforePopup)
			beforePopup();
		QComboBox::showPopup();
	}

protected:
	// 配信中にマウスのホイールが当たっただけで画面が切り替わらないようにする(選ぶ時はクリック)
	void wheelEvent(QWheelEvent *e) override { e->ignore(); }
};

struct SiteDef {
	const char *id;
	const char *title;
	const char *server; // よく使う送り先(空なら手で入れる)
	const char *page;   // 配信を始める時に開くページ(ページで配信を始めるサイト。無ければ nullptr)
	int screen;         // Screen
	int kbps;
};
const SiteDef SITES[] = {
	{"youtube_h", "YouTube 横", "rtmp://a.rtmp.youtube.com/live2", nullptr, SCREEN_HORIZONTAL, 6000},
	{"youtube_v", "YouTube 縦", "rtmp://a.rtmp.youtube.com/live2", nullptr, SCREEN_MAIN, 6000},
	{"twitch", "Twitch", "rtmp://live.twitch.tv/app", nullptr, SCREEN_HORIZONTAL, 6000},
	// TikTok は、ページで「LIVEを開始」を押して始まる(キーは、ふつうは次からも同じ)
	{"tiktok", "TikTok LIVE", "", "https://livecenter.tiktok.com/producer", SCREEN_MAIN, 6000},
	{"other", "その他", "", nullptr, SCREEN_HORIZONTAL, 6000},
};
const int SITE_COUNT = (int)(sizeof(SITES) / sizeof(SITES[0]));

class SimulcastDock;
extern SimulcastDock *dock;

// 1つのサイトぶんの設定と、配信の部品
struct Site {
	SimulcastDock *owner = nullptr;
	int index = 0;
	QCheckBox *use = nullptr;
	QLineEdit *server = nullptr, *key = nullptr;
	SceneCombo *screen = nullptr;
	QString wanted; // 保存されていた「送る画面」(シーンがまだ読み込まれていない時のため)
	obs_view_t *view = nullptr; // そのサイト専用の描画。配信中は、ここに入れるシーンを替えて画面を切り替える
	kantan::SiteAudio *audio = nullptr; // そのサイト専用の音(選んだ画面で鳴る音だけ)
	kantan::AudioList *sounds = nullptr;
	QSpinBox *bitrate = nullptr;
	QLabel *status = nullptr;
	QCheckBox *openPage = nullptr; // 配信開始の時にページを開く(page のあるサイトだけ)
	bool failed = false;

	obs_encoder_t *venc = nullptr;
	obs_encoder_t *aenc = nullptr;
	obs_service_t *service = nullptr;
	obs_output_t *output = nullptr;

	bool running() const { return output != nullptr; }
};

class SimulcastDock : public QWidget {
public:
	explicit SimulcastDock(QWidget *parent = nullptr) : QWidget(parent)
	{
		tabs = new QTabWidget;
		for (int i = 0; i < SITE_COUNT; i++)
			sites.push_back(make_site(i));

		button = new QPushButton("配信開始");
		summary = new QLabel("止まっています");
		summary->setWordWrap(true);

		auto *box = new QVBoxLayout(this);
		box->addWidget(tabs, 1); // 余った高さは、音の一覧が使う
		box->addWidget(button);
		box->addWidget(summary);

		connect(button, &QPushButton::clicked, [this]() { any_running() ? stop_all() : start_all(); });

		// 配信中、OBSや横画面でシーンを替えた時に、送っている画面も合わせる
		follow = new QTimer(this);
		follow->setInterval(50);
		connect(follow, &QTimer::timeout, [this]() {
			for (Site *s : sites)
				refresh_view(s);
		});

		load();
		obs_frontend_add_event_callback(on_event, this);
		kantan::hcanvas_set_cleanup_callback(on_hcanvas_cleanup, this);
	}

	~SimulcastDock() override
	{
		// OBS がパネルを片付けた後に、片付いたパネルを使わないようにする(使うと空の設定で上書きしていた 12/12)
		if (dock == this)
			dock = nullptr;
		obs_frontend_remove_event_callback(on_event, this);
		kantan::hcanvas_set_cleanup_callback(nullptr, nullptr);
		for (Site *s : sites) {
			stop(s, nullptr);
			s->sounds->clear();
			kantan::site_audio_destroy(s->audio);
			delete s;
		}
		sites.clear();
	}

	void shutdown()
	{
		save();
		stop_everything();
		changingCollection = true; // この後 OBS がシーンを片付けるので、もう触らない
		clear_sounds();
	}

	void clear_sounds()
	{
		for (Site *s : sites)
			s->sounds->clear();
	}

	void stop_everything()
	{
		for (Site *s : sites)
			stop(s, nullptr);
	}

	// 横画面がなくなる前(シーンコレクションの切り替え・終了): 横画面を送っているサイトを止める
	static void on_hcanvas_cleanup(void *data)
	{
		auto *self = static_cast<SimulcastDock *>(data);
		for (Site *s : self->sites)
			if (s->running() && key_is_horizontal(s->wanted))
				self->stop(s, nullptr);
		self->update_summary();
	}

	// 出力が止まった時(相手に切られた・つながらない)。OBS の別の糸から呼ばれるので、画面の糸へ回す
	static void on_output_stop(void *data, calldata_t *cd)
	{
		auto *site = static_cast<Site *>(data);
		long long code = calldata_int(cd, "code");
		QPointer<SimulcastDock> guard(site->owner);
		QMetaObject::invokeMethod(
			site->owner,
			[guard, site, code]() {
				if (!guard)
					return;
				if (code == OBS_OUTPUT_SUCCESS) {
					guard->stop(site, nullptr);
				} else {
					QString why = QString("止まりました(つながりませんでした。URLとキーを確かめてください。番号 %1)").arg(code);
					guard->stop(site, &why);
				}
				guard->update_summary();
			},
			Qt::QueuedConnection);
	}

private:
	QTabWidget *tabs;
	std::vector<Site *> sites;
	QPushButton *button;
	QLabel *summary;
	bool dockShown = false;
	bool hdockShown = false;
	QTimer *follow = nullptr;
	bool changingCollection = false; // シーンコレクションの切り替え中は、シーンに触らない

	Site *make_site(int i)
	{
		const SiteDef &def = SITES[i];
		auto *s = new Site;
		s->owner = this;
		s->index = i;
		s->audio = kantan::site_audio_create();

		auto *page = new QWidget;
		auto *pageBox = new QVBoxLayout(page);
		auto *form = new QFormLayout;
		pageBox->addLayout(form);
		s->use = new QCheckBox("このサイトに配信する");
		s->server = new QLineEdit(def.server);
		s->server->setPlaceholderText("rtmp://...");
		s->key = new QLineEdit;
		s->key->setEchoMode(QLineEdit::Password);
		auto *showKey = new QCheckBox("表示");
		auto *keyRow = new QHBoxLayout;
		keyRow->addWidget(s->key, 1);
		keyRow->addWidget(showKey);
		s->screen = new SceneCombo;
		s->wanted = key_of_screen(def.screen);
		fill_screens(s);
		s->screen->beforePopup = [this, s]() { fill_screens(s); };
		connect(s->screen, &QComboBox::currentIndexChanged, [this, s](int) {
			const QString k = s->screen->currentData().toString();
			if (k.isEmpty() || k == s->wanted)
				return;
			s->wanted = k;
			s->sounds->refresh();
			if (s->running())
				switch_live(s);
		});
		s->bitrate = new QSpinBox;
		s->bitrate->setRange(500, 51000);
		s->bitrate->setSingleStep(500);
		s->bitrate->setSuffix(" kbps");
		s->bitrate->setValue(def.kbps);
		s->status = new QLabel("止まっています");
		s->status->setWordWrap(true);

		form->addRow(s->use);
		if (def.page) {
			auto *pageBtn = new QPushButton("TikTok のページを開く(キーを出す)");
			s->openPage = new QCheckBox("配信開始の時に、このページも開く");
			s->openPage->setChecked(true);
			auto *note = new QLabel("キーは、はじめの1回だけページで出して下に入れます(ふつうは次からも同じです)。"
						"「配信開始」のあと、ページで「LIVEを開始」を押してください。");
			note->setWordWrap(true);
			const QString url = QString::fromUtf8(def.page);
			connect(pageBtn, &QPushButton::clicked, [url]() { QDesktopServices::openUrl(QUrl(url)); });
			form->addRow(pageBtn);
			form->addRow(s->openPage);
			form->addRow(note);
		}
		form->addRow("サーバーURL", s->server);
		form->addRow("ストリームキー", keyRow);
		form->addRow("送る画面", s->screen);
		form->addRow("画質", s->bitrate);
		auto *soundTitle = new QLabel("鳴る音(送る画面で選んだシーンの音)");
		soundTitle->setToolTip("このサイトへ流れる音です。音量とミュートは OBS の音声ミキサーと共通で、ほかのサイトでも同じになります");
		pageBox->addWidget(soundTitle);
		s->sounds = new kantan::AudioList([this, s]() { return changingCollection ? nullptr : screen_source(s->wanted); });
		pageBox->addWidget(s->sounds);
		pageBox->addWidget(s->status);
		pageBox->addStretch(1);
		// パネルが低い時は、文字が重ならないようにスクロールさせる
		auto *scroll = new QScrollArea;
		scroll->setWidget(page);
		scroll->setWidgetResizable(true);
		scroll->setFrameShape(QFrame::NoFrame);
		scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
		scroll->setMinimumWidth(page->minimumSizeHint().width() + 20);
		tabs->addTab(scroll, def.title);

		connect(showKey, &QCheckBox::toggled,
			[s](bool on) { s->key->setEchoMode(on ? QLineEdit::Normal : QLineEdit::Password); });
		connect(s->use, &QCheckBox::toggled, [this, s](bool) { mark_tab(s); });
		return s;
	}

	// 「送る画面」の一覧を作り直す(選んでいたものはそのまま)
	void fill_screens(Site *s)
	{
		const QString keep = s->wanted;
		QSignalBlocker block(s->screen);
		s->screen->clear();
		// 配信中は映像の縦横を変えられないので、同じ向きの画面だけを出す
		const bool showV = !s->running() || !key_is_horizontal(keep);
		const bool showH = !s->running() || key_is_horizontal(keep);
		if (showV)
			s->screen->addItem("OBSの画面(いま映しているもの)", KEY_MAIN);
		if (showH)
			s->screen->addItem("横画面(いま映しているもの)", KEY_H);
		obs_frontend_source_list list = {};
		obs_frontend_get_scenes(&list);
		for (size_t i = 0; showV && i < list.sources.num; i++) {
			const QString n = QString::fromUtf8(obs_source_get_name(list.sources.array[i]));
			s->screen->addItem("縦のシーン: " + n, "v:" + n);
		}
		obs_frontend_source_list_free(&list);
		for (const std::string &name : kantan::hcanvas_scene_names()) {
			if (!showH)
				break;
			const QString n = QString::fromUtf8(name.c_str());
			s->screen->addItem("横のシーン: " + n, "hs:" + n);
		}
		int at = s->screen->findData(keep);
		if (at < 0 && !keep.isEmpty()) {
			// 保存されていたシーンが今は無い(名前が変わった・まだ読み込み前)。消さずに残しておく
			const QString n = keep.mid(keep.indexOf(':') + 1);
			s->screen->addItem((keep.startsWith("hs:") ? "横のシーン: " : "縦のシーン: ") + n + "(見つかりません)", keep);
			at = s->screen->count() - 1;
		}
		s->screen->setCurrentIndex(at < 0 ? 0 : at);
		s->wanted = keep;
	}

	void fill_all_screens()
	{
		for (Site *s : sites)
			fill_screens(s);
	}

	// 「送る画面」の中身(強い参照を返す。使い終わったら obs_source_release)。無ければ nullptr
	static obs_source_t *screen_source(const QString &key)
	{
		if (key == KEY_MAIN)
			return obs_get_output_source(0); // OBS本体の画面(切り替えの効果もそのまま映る)
		if (key == KEY_H)
			return kantan::hcanvas_current_source();
		const std::string name = key.mid(key.indexOf(':') + 1).toStdString();
		return key.startsWith("hs:") ? kantan::hcanvas_scene_source(name.c_str()) : obs_get_source_by_name(name.c_str());
	}

	// 送っている画面を、いまの選び方に合わせる(替わっていなければ何もしない)
	void refresh_view(Site *s)
	{
		if (!s->view || changingCollection)
			return;
		obs_source_t *want = screen_source(s->wanted);
		obs_source_t *now = obs_view_get_source(s->view, 0);
		// 見つからない時(名前の変更・削除)は、消されていなければ今の映像のまま続ける
		if (want ? want != now : (now && obs_source_removed(now)))
			obs_view_set_source(s->view, 0, want);
		// 音も同じシーンに合わせる(デスクトップ音声・マイクが変わった時もここで付いていく)
		if (want)
			kantan::site_audio_set_scene(s->audio, want);
		else if (!now || obs_source_removed(now))
			kantan::site_audio_set_scene(s->audio, nullptr);
		obs_source_release(now);
		obs_source_release(want);
	}

	// 配信中に「送る画面」を選び直した時: 配信は続けたまま、映像だけ替える
	void switch_live(Site *s)
	{
		refresh_view(s);
		obs_log(LOG_INFO, "[%s] switched screen while live", SITES[s->index].id);
		set_site_status(s, QString("配信中(%1)").arg(s->screen->currentText()), false);
		save();
	}

	void mark_tab(Site *s)
	{
		QString t = SITES[s->index].title;
		if (s->running())
			t = "● " + t;
		else if (s->use->isChecked())
			t = "○ " + t;
		tabs->setTabText(s->index, t);
	}

	bool any_running() const
	{
		for (Site *s : sites)
			if (s->running())
				return true;
		return false;
	}

	static void on_event(enum obs_frontend_event event, void *data)
	{
		auto *self = static_cast<SimulcastDock *>(data);
		switch (event) {
		case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
			self->changingCollection = false;
			self->fill_all_screens();
			break;
		case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED:
			self->fill_all_screens();
			break;
		case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
			// シーンを選んで送っているサイトは、シーンが入れかわる前に止める
			for (Site *s : self->sites)
				if (s->running() && s->wanted.startsWith("v:"))
					self->stop(s, nullptr);
			// 「OBSの画面」を送っているサイトは続ける。古いシーンをつかんだままにしないよう、いったん外す
			self->changingCollection = true;
			for (Site *s : self->sites)
				if (s->view) {
					obs_view_set_source(s->view, 0, nullptr);
					kantan::site_audio_set_scene(s->audio, nullptr);
				}
			self->clear_sounds();
			self->update_summary();
			break;
		case OBS_FRONTEND_EVENT_FINISHED_LOADING:
			self->changingCollection = false;
			self->fill_all_screens();
			self->show_dock_first_time();
			// 開発中の自動テスト用(この環境変数があるときだけ、起動したらすぐ配信を始める)
			if (getenv("KANTAN_SIMULCAST_TEST_AUTOSTART"))
				self->start_all();
			self->test_switches();
			break;
		case OBS_FRONTEND_EVENT_EXIT:
			self->shutdown();
			break;
		default:
			break;
		}
	}

	// 入れて最初の起動だけ、パネルを見える状態にする(OBS は新しいパネルを隠して追加するため)
	void show_dock_first_time()
	{
		if (!dockShown) {
			if (auto *d = qobject_cast<QDockWidget *>(parentWidget())) {
				d->setVisible(true);
				d->raise();
			}
			dockShown = true;
		}
		if (!hdockShown) {
			kantan::hcanvas_show_dock();
			hdockShown = true;
		}
		save();
	}


	// 設定はこのプラグイン専用のファイルに置く(OBSのプロファイルと同じく、パソコンの中だけ)
	static std::string config_file()
	{
		char *dir = obs_module_config_path("");
		if (dir) {
			os_mkdirs(dir);
			bfree(dir);
		}
		char *p = obs_module_config_path("settings.json");
		std::string s = p ? p : "";
		bfree(p);
		return s;
	}

	void load()
	{
		obs_data_t *d = obs_data_create_from_json_file(config_file().c_str());
		if (!d)
			return;
		dockShown = obs_data_get_bool(d, "dock_shown");
		hdockShown = obs_data_get_bool(d, "hdock_shown");
		obs_data_t *all = obs_data_get_obj(d, "sites");
		for (Site *s : sites) {
			obs_data_t *o = all ? obs_data_get_obj(all, SITES[s->index].id) : nullptr;
			bool old = false;
			// 試作 0.1 の1サイトぶんの設定は「その他」に入れる
			if (!o && !all && strcmp(SITES[s->index].id, "other") == 0 && obs_data_has_user_value(d, "server")) {
				o = d;
				obs_data_addref(o);
				old = true;
			}
			if (!o)
				continue;
			s->use->setChecked(old || obs_data_get_bool(o, "use"));
			if (s->openPage && obs_data_has_user_value(o, "open_page"))
				s->openPage->setChecked(obs_data_get_bool(o, "open_page"));
			if (obs_data_has_user_value(o, "server"))
				s->server->setText(QString::fromUtf8(obs_data_get_string(o, "server")));
			s->key->setText(QString::fromUtf8(obs_data_get_string(o, "key")));
			if (obs_data_has_user_value(o, "screen_key")) {
				s->wanted = QString::fromUtf8(obs_data_get_string(o, "screen_key"));
				fill_screens(s);
			} else if (obs_data_has_user_value(o, "screen")) {
				int z = (int)obs_data_get_int(o, "screen");
				if (z == SCREEN_MAIN || z == SCREEN_HORIZONTAL) {
					s->wanted = key_of_screen(z);
					fill_screens(s);
				}
			}
			if (obs_data_has_user_value(o, "bitrate"))
				s->bitrate->setValue((int)obs_data_get_int(o, "bitrate"));
			obs_data_release(o);
			mark_tab(s);
		}
		obs_data_release(all);
		obs_data_release(d);
	}

	void save()
	{
		// サイトの欄がまだ無い・もう無い時は保存しない(空の設定で上書きしないため)
		if ((int)sites.size() != SITE_COUNT)
			return;
		obs_data_t *d = obs_data_create();
		obs_data_set_bool(d, "dock_shown", dockShown);
		obs_data_set_bool(d, "hdock_shown", hdockShown);
		obs_data_t *all = obs_data_create();
		for (Site *s : sites) {
			obs_data_t *o = obs_data_create();
			obs_data_set_bool(o, "use", s->use->isChecked());
			obs_data_set_string(o, "server", s->server->text().trimmed().toUtf8().constData());
			obs_data_set_string(o, "key", s->key->text().trimmed().toUtf8().constData());
			obs_data_set_string(o, "screen_key", s->wanted.toUtf8().constData());
			obs_data_set_int(o, "screen", key_is_horizontal(s->wanted) ? SCREEN_HORIZONTAL : SCREEN_MAIN);
			obs_data_set_int(o, "bitrate", s->bitrate->value());
			if (s->openPage)
				obs_data_set_bool(o, "open_page", s->openPage->isChecked());
			obs_data_set_obj(all, SITES[s->index].id, o);
			obs_data_release(o);
		}
		obs_data_set_obj(d, "sites", all);
		obs_data_release(all);
		obs_data_save_json_safe(d, config_file().c_str(), "tmp", "bak");
		obs_data_release(d);
	}

	void set_site_status(Site *s, const QString &text, bool failed)
	{
		s->failed = failed;
		s->status->setText(text);
		bool on = s->running();
		s->use->setEnabled(!on);
		s->server->setEnabled(!on);
		s->key->setEnabled(!on);
		s->screen->setToolTip(on ? "配信中でも選び直せます(同じ向きの画面だけ)" : "");
		s->bitrate->setEnabled(!on);
		mark_tab(s);
	}

	void update_summary()
	{
		QStringList on, ng;
		for (Site *s : sites) {
			if (s->running())
				on << SITES[s->index].title;
			else if (s->failed)
				ng << SITES[s->index].title;
		}
		if (on.isEmpty())
			follow->stop();
		else if (!follow->isActive())
			follow->start();
		button->setText(on.isEmpty() ? "配信開始" : "配信終了");
		QString t = on.isEmpty() ? "止まっています" : "配信中: " + on.join("・");
		if (!ng.isEmpty())
			t += "\n始められなかったサイト: " + ng.join("・") + "(タブで理由を見られます)";
		summary->setText(t);
	}

	void start_all()
	{
		save();
		int picked = 0;
		for (Site *s : sites) {
			if (!s->use->isChecked())
				continue;
			picked++;
			start(s);
			// TikTok など: 送り始めたら、「LIVEを開始」を押すページを開く
			if (s->running() && s->openPage && s->openPage->isChecked())
				QDesktopServices::openUrl(QUrl(QString::fromUtf8(SITES[s->index].page)));
		}
		update_summary();
		if (!picked)
			summary->setText("配信したいサイトのタブで「このサイトに配信する」にチェックを入れてください");
	}

	// 開発中の自動テスト用: KANTAN_SIMULCAST_TEST_SWITCH="サイト=送る画面;..." を、起動の10秒後から5秒おきに選ぶ。
	// ほかに obs=シーン(OBS本体の切り替え)・stop=・start=・tab=サイト・grab=画像の保存先・
	// volume=0〜1000 と mute=(開いているタブの、いちばん上の音)・collection=名前 が使える
	void test_switches()
	{
		const QStringList steps = qEnvironmentVariable("KANTAN_SIMULCAST_TEST_SWITCH").split(';', Qt::SkipEmptyParts);
		for (int n = 0; n < steps.size(); n++) {
			const QString site = steps[n].section('=', 0, 0), key = steps[n].section('=', 1);
			QTimer::singleShot(10000 + n * 5000, this, [this, site, key]() {
				if (site == "stop")
					return stop_all();
				if (site == "start")
					return start_all();
				if (site == "volume" || site == "mute") {
					QWidget *list = sites[tabs->currentIndex()]->sounds;
					if (auto *slider = list->findChild<QSlider *>(); slider && site == "volume")
						slider->setValue(key.toInt());
					if (auto *mute = list->findChild<QToolButton *>(); mute && site == "mute")
						mute->click();
					return;
				}
				if (site == "collection")
					return obs_frontend_set_current_scene_collection(key.toUtf8().constData());
				if (site == "grab") {
					grab().save(key);
					return;
				}
				if (site == "tab") {
					if (auto *d = qobject_cast<QDockWidget *>(parentWidget())) {
						d->show();
						d->raise();
					}
					for (Site *s : sites)
						if (key == SITES[s->index].id)
							tabs->setCurrentIndex(s->index);
					return;
				}
				if (site == "obs") { // OBS本体のシーンを切り替える
					obs_source_t *scene = obs_get_source_by_name(key.toUtf8().constData());
					obs_frontend_set_current_scene(scene);
					obs_source_release(scene);
					return;
				}
				for (Site *s : sites) {
					if (site != SITES[s->index].id)
						continue;
					fill_screens(s);
					const int at = s->screen->findData(key);
					obs_log(LOG_INFO, "test switch %s: %s", SITES[s->index].id, at < 0 ? "not listed" : "ok");
					if (at >= 0)
						s->screen->setCurrentIndex(at);
				}
			});
		}
	}

	void stop_all()
	{
		for (Site *s : sites)
			stop(s, nullptr);
		update_summary();
	}

	void start(Site *s)
	{
		std::string url = s->server->text().trimmed().toStdString();
		std::string sk = s->key->text().trimmed().toStdString();
		if (url.empty()) {
			set_site_status(s, "サーバーURLを入れてください", true);
			return;
		}
		const QString key = s->wanted.isEmpty() ? QString(KEY_MAIN) : s->wanted;
		const QString label = s->screen->currentText();
		const bool horiz = key_is_horizontal(key);
		s->wanted = key;
		// 選んだ画面を、このサイト専用に描く(縦はOBSと同じ大きさ、横は横画面の大きさ)。
		// いつも専用の描画を通すので、配信を止めずに中身のシーンを替えられる
		obs_source_t *src = screen_source(key);
		if (!src) {
			if (key == KEY_MAIN || key == KEY_H)
				set_site_status(s, "画面がまだ用意できていません(OBSを開き直してください)", true);
			else
				set_site_status(s, QString("シーン「%1」が見つかりません。送る画面を選び直してください").arg(key.mid(key.indexOf(':') + 1)), true);
			return;
		}
		obs_video_info ovi;
		obs_get_video_info(&ovi);
		// 配信の色の形式は、OBS の設定に関係なく、どのスマホでも再生できる物(NV12 = 4:2:0)に固定する。
		// OBS が透過録画用(BGRA・RGB・I444)だと H.264 が High 4:4:4 になり、TikTok のように送った映像をそのまま配るサイトで、
		// 端末によって固まる(スマホの多くは 4:4:4 をハードウェアで再生できない)。10ビット・HDR の設定の時も同じ
		ovi.output_format = VIDEO_FORMAT_NV12;
		ovi.colorspace = VIDEO_CS_709;
		ovi.range = VIDEO_RANGE_PARTIAL;
		ovi.gpu_conversion = true;
		if (horiz) {
			ovi.base_width = ovi.output_width = kantan::H_WIDTH;
			ovi.base_height = ovi.output_height = kantan::H_HEIGHT;
		} else if (key != KEY_MAIN) {
			ovi.output_width = ovi.base_width;
			ovi.output_height = ovi.base_height;
		}
		s->view = obs_view_create();
		obs_view_set_source(s->view, 0, src);
		obs_source_release(src);
		video_t *video = obs_view_add2(s->view, &ovi);
		if (!video) {
			stop(s, nullptr);
			set_site_status(s, "シーンの映像を用意できませんでした", true);
			return;
		}
		audio_t *audio = kantan::site_audio_start(s->audio, s->view, SITES[s->index].id);
		if (!audio) {
			stop(s, nullptr);
			set_site_status(s, "音を用意できませんでした", true);
			return;
		}
		refresh_view(s); // 音を選んだシーンに合わせる
		const int scr = key_is_horizontal(key) ? SCREEN_HORIZONTAL : SCREEN_MAIN;
		const int i = s->index;
		auto name = [i](const char *what) { return std::string("kantan-simulcast-") + what + "-" + SITES[i].id; };

		const char *vid = pick_video_encoder();
		obs_data_t *vs = obs_data_create();
		obs_data_set_string(vs, "rate_control", "CBR");
		obs_data_set_int(vs, "bitrate", s->bitrate->value());
		obs_data_set_int(vs, "keyint_sec", 2);
		if (strcmp(vid, "obs_x264") == 0)
			obs_data_set_string(vs, "preset", "veryfast");
		s->venc = obs_video_encoder_create(vid, name("video").c_str(), vs, nullptr);
		obs_data_release(vs);

		obs_data_t *as = obs_data_create();
		obs_data_set_int(as, "bitrate", 160);
		s->aenc = obs_audio_encoder_create("ffmpeg_aac", name("audio").c_str(), as, 0, nullptr);
		obs_data_release(as);

		obs_data_t *ss = obs_data_create();
		obs_data_set_string(ss, "server", url.c_str());
		obs_data_set_string(ss, "key", sk.c_str());
		s->service = obs_service_create("rtmp_custom", name("service").c_str(), ss, nullptr);
		obs_data_release(ss);

		s->output = obs_output_create("rtmp_output", name("output").c_str(), nullptr, nullptr);
		if (!s->venc || !s->aenc || !s->service || !s->output) {
			stop(s, nullptr);
			set_site_status(s, "配信の準備に失敗しました", true);
			return;
		}
		obs_encoder_set_video(s->venc, video);
		obs_encoder_set_audio(s->aenc, audio);
		obs_output_set_video_encoder(s->output, s->venc);
		obs_output_set_audio_encoder(s->output, s->aenc, 0);
		obs_output_set_service(s->output, s->service);
		signal_handler_connect(obs_output_get_signal_handler(s->output), "stop", on_output_stop, s);

		if (!obs_output_start(s->output)) {
			const char *err = obs_output_get_last_error(s->output);
			QString why = err ? QString::fromUtf8(err) : QString("URLとキーを確かめてください");
			stop(s, nullptr);
			set_site_status(s, "始められませんでした: " + why, true);
			return;
		}
		obs_log(LOG_INFO, "[%s] started (%s, screen %d, %d kbps)", SITES[i].id, vid, scr, s->bitrate->value());
		set_site_status(s, QString("配信中(%1)").arg(label), false);
	}

	void stop(Site *s, const QString *why)
	{
		if (s->output) {
			signal_handler_disconnect(obs_output_get_signal_handler(s->output), "stop", on_output_stop, s);
			if (obs_output_active(s->output))
				obs_output_force_stop(s->output);
			obs_output_release(s->output);
			s->output = nullptr;
			obs_log(LOG_INFO, "[%s] stopped", SITES[s->index].id);
		}
		if (s->service) {
			obs_service_release(s->service);
			s->service = nullptr;
		}
		if (s->venc) {
			obs_encoder_release(s->venc);
			s->venc = nullptr;
		}
		if (s->aenc) {
			obs_encoder_release(s->aenc);
			s->aenc = nullptr;
		}
		kantan::site_audio_stop(s->audio);
		if (s->view) {
			obs_view_remove(s->view);
			obs_view_set_source(s->view, 0, nullptr);
			obs_view_destroy(s->view);
			s->view = nullptr;
		}
		if (s->status)
			set_site_status(s, why ? *why : QString("止まっています"), why != nullptr);
	}
};

SimulcastDock *dock = nullptr;

} // namespace

extern "C" void kantan_dock_load(void)
{
	kantan::site_audio_register();
	kantan::hcanvas_load();
	dock = new SimulcastDock();
	if (!obs_frontend_add_dock_by_id("kantan-simulcast", "かんたん同時配信", dock)) {
		delete dock;
		dock = nullptr;
	}
}

extern "C" void kantan_dock_unload(void)
{
	// パネル自体は OBS が片付ける。ここでは配信だけ確実に止める(設定は終了の知らせの時に保存済み)
	if (dock)
		dock->stop_everything();
	kantan::hcanvas_unload();
}
