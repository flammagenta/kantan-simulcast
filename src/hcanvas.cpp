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

// 横画面: OBS本体とは別のキャンバス(1920×1080)と、それを作るためのパネル
//  - プレビュー(ドラッグで移動、四すみで大きさを変える、右クリックで操作)
//  - 横画面のシーン一覧(押したシーンがそのまま横画面に出る)
//  - 選んだシーンのソース一覧(OBSにあるソースや縦のシーンを入れる・新しく作る)
// キャンバスとシーンは OBS のシーンコレクションに保存される(OBS 31 以降の仕組み)。

#include "kantan.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>
#include <graphics/matrix4.h>
#include <graphics/vec2.h>
#include <graphics/vec3.h>

#include <QCursor>
#include <QDockWidget>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>

#include <algorithm>
#include <functional>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace kantan {

namespace {

const char *CANVAS_NAME = "かんたん同時配信 横画面";
const char *SAVE_KEY = "kantan-simulcast";

std::mutex g_mutex;
obs_canvas_t *g_canvas = nullptr; // 強い参照
std::string g_pendingScene;       // 保存されていた「横画面に出していたシーン」
void (*g_cleanupCb)(void *) = nullptr;
void *g_cleanupData = nullptr;

obs_canvas_t *canvas_ref()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_canvas ? obs_canvas_get_ref(g_canvas) : nullptr;
}

void make_ovi(obs_video_info &ovi)
{
	obs_get_video_info(&ovi);
	ovi.base_width = ovi.output_width = H_WIDTH;
	ovi.base_height = ovi.output_height = H_HEIGHT;
}

struct NameList {
	std::vector<std::string> names;
};

std::vector<std::string> scene_names(obs_canvas_t *c)
{
	NameList list;
	obs_canvas_enum_scenes(
		c,
		[](void *p, obs_source_t *s) {
			static_cast<NameList *>(p)->names.push_back(obs_source_get_name(s));
			return true;
		},
		&list);
	return list.names;
}

std::string current_scene_name(obs_canvas_t *c)
{
	obs_source_t *s = obs_canvas_get_channel(c, 0);
	std::string n = s ? obs_source_get_name(s) : "";
	obs_source_release(s);
	return n;
}

void set_current_scene(obs_canvas_t *c, const std::string &name)
{
	obs_scene_t *scene = obs_canvas_get_scene_by_name(c, name.c_str());
	obs_canvas_set_channel(c, 0, scene ? obs_scene_get_source(scene) : nullptr);
	obs_scene_release(scene);
}

// シーンコレクションを読み終わった時: 横画面が無ければ作る。あれば映像を用意する
void ensure_canvas()
{
	obs_video_info ovi;
	make_ovi(ovi);
	obs_canvas_t *c = obs_get_canvas_by_name(CANVAS_NAME);
	if (!c) {
		c = obs_frontend_add_canvas(CANVAS_NAME, &ovi, ACTIVATE | SCENE_REF);
		obs_log(LOG_INFO, "horizontal canvas created");
	} else if (!obs_canvas_has_video(c)) {
		obs_canvas_reset_video(c, &ovi);
	}
	if (!c)
		return;

	auto names = scene_names(c);
	if (names.empty()) {
		obs_scene_t *s = obs_canvas_scene_create(c, "横シーン 1");
		obs_scene_release(s);
		names = scene_names(c);
	}
	std::string want = g_pendingScene;
	if (want.empty() || std::find(names.begin(), names.end(), want) == names.end())
		want = names.empty() ? "" : names.front();
	set_current_scene(c, want);

	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_canvas)
		obs_canvas_release(g_canvas);
	g_canvas = c;
}

void drop_canvas()
{
	if (g_cleanupCb)
		g_cleanupCb(g_cleanupData);
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_canvas)
		obs_canvas_release(g_canvas);
	g_canvas = nullptr;
}

// ---- アイテムの位置計算 ----

struct Box {
	vec2 p[4]; // 左上・右上・右下・左下(キャンバスの座標)
};

Box item_box(obs_sceneitem_t *item)
{
	matrix4 m;
	obs_sceneitem_get_box_transform(item, &m);
	Box b;
	const float uv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
	for (int i = 0; i < 4; i++) {
		vec3 v;
		vec3_set(&v, uv[i][0], uv[i][1], 0.0f);
		vec3_transform(&v, &v, &m);
		vec2_set(&b.p[i], v.x, v.y);
	}
	return b;
}

bool inside(const Box &b, float x, float y)
{
	// 四角形(凸)の中か: すべての辺で同じ向きなら中
	int sign = 0;
	for (int i = 0; i < 4; i++) {
		const vec2 &a = b.p[i], &c = b.p[(i + 1) % 4];
		float cross = (c.x - a.x) * (y - a.y) - (c.y - a.y) * (x - a.x);
		int s = cross > 0 ? 1 : (cross < 0 ? -1 : 0);
		if (s == 0)
			continue;
		if (sign == 0)
			sign = s;
		else if (s != sign)
			return false;
	}
	return true;
}

void bounds_of(const Box &b, float &x0, float &y0, float &x1, float &y1)
{
	x0 = x1 = b.p[0].x;
	y0 = y1 = b.p[0].y;
	for (int i = 1; i < 4; i++) {
		x0 = std::min(x0, b.p[i].x);
		x1 = std::max(x1, b.p[i].x);
		y0 = std::min(y0, b.p[i].y);
		y1 = std::max(y1, b.p[i].y);
	}
}

// 回転していない時、基準点を左上にして、位置=見た目の左上にそろえる(このあとの移動・拡大が簡単になる)
void normalize_top_left(obs_sceneitem_t *item)
{
	if (obs_sceneitem_get_rot(item) != 0.0f)
		return;
	if (obs_sceneitem_get_alignment(item) == (OBS_ALIGN_TOP | OBS_ALIGN_LEFT))
		return;
	float x0, y0, x1, y1;
	bounds_of(item_box(item), x0, y0, x1, y1);
	obs_sceneitem_set_alignment(item, OBS_ALIGN_TOP | OBS_ALIGN_LEFT);
	vec2 pos = {x0, y0};
	obs_sceneitem_set_pos(item, &pos);
}

void fit_to_screen(obs_sceneitem_t *item)
{
	vec2 pos = {0, 0}, bounds = {(float)H_WIDTH, (float)H_HEIGHT};
	obs_sceneitem_set_rot(item, 0.0f);
	obs_sceneitem_set_alignment(item, OBS_ALIGN_TOP | OBS_ALIGN_LEFT);
	obs_sceneitem_set_pos(item, &pos);
	obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
	obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
	obs_sceneitem_set_bounds(item, &bounds);
}

// ---- プレビュー ----

class Preview : public QWidget {
public:
	std::function<void(QMouseEvent *)> onPress, onMove, onRelease, onMenu;

	explicit Preview(QWidget *parent = nullptr) : QWidget(parent)
	{
		setAttribute(Qt::WA_PaintOnScreen);
		setAttribute(Qt::WA_StaticContents);
		setAttribute(Qt::WA_NoSystemBackground);
		setAttribute(Qt::WA_OpaquePaintEvent);
		setAttribute(Qt::WA_NativeWindow);
		setMouseTracking(true);
		setMinimumSize(192, 108);
	}

	~Preview() override { destroy_display(); }

	QPaintEngine *paintEngine() const override { return nullptr; }

	// 選んでいるアイテムの枠(画面の糸で更新、描く糸で読む)
	void set_selection(const Box *b)
	{
		std::lock_guard<std::mutex> lock(selMutex);
		hasSel = b != nullptr;
		if (b)
			sel = *b;
	}

	// ウィジェット上の点 → キャンバスの点
	bool to_canvas(const QPointF &p, float &x, float &y) const
	{
		const double r = devicePixelRatioF();
		const double cx = width() * r, cy = height() * r;
		const double s = std::min(cx / H_WIDTH, cy / H_HEIGHT);
		if (s <= 0)
			return false;
		const double ox = (cx - H_WIDTH * s) / 2, oy = (cy - H_HEIGHT * s) / 2;
		x = (float)((p.x() * r - ox) / s);
		y = (float)((p.y() * r - oy) / s);
		return true;
	}

	// キャンバス上の長さ(画面の px ぶん)
	float canvas_len(float px) const
	{
		const double r = devicePixelRatioF();
		const double s = std::min(width() * r / H_WIDTH, height() * r / H_HEIGHT);
		return s > 0 ? (float)(px * r / s) : px;
	}

protected:
	void showEvent(QShowEvent *e) override
	{
		QWidget::showEvent(e);
		create_display();
	}
	void resizeEvent(QResizeEvent *e) override
	{
		QWidget::resizeEvent(e);
		if (display) {
			const double r = devicePixelRatioF();
			obs_display_resize(display, (uint32_t)(width() * r), (uint32_t)(height() * r));
		}
	}
	void mousePressEvent(QMouseEvent *e) override
	{
		if (e->button() == Qt::RightButton) {
			if (onMenu)
				onMenu(e);
		} else if (onPress) {
			onPress(e);
		}
	}
	void mouseMoveEvent(QMouseEvent *e) override
	{
		if (onMove)
			onMove(e);
	}
	void mouseReleaseEvent(QMouseEvent *e) override
	{
		if (onRelease)
			onRelease(e);
	}

private:
	obs_display_t *display = nullptr;
	std::mutex selMutex;
	bool hasSel = false;
	Box sel;

	void create_display()
	{
		if (display || !windowHandle())
			return;
		const double r = devicePixelRatioF();
		gs_init_data info = {};
		info.cx = (uint32_t)(width() * r);
		info.cy = (uint32_t)(height() * r);
		info.format = GS_BGRA;
		info.zsformat = GS_ZS_NONE;
#ifdef _WIN32
		info.window.hwnd = (HWND)winId();
#endif
		display = obs_display_create(&info, 0x1e1e1e);
		if (display)
			obs_display_add_draw_callback(display, draw, this);
	}

	void destroy_display()
	{
		if (!display)
			return;
		obs_display_remove_draw_callback(display, draw, this);
		obs_display_destroy(display);
		display = nullptr;
	}

	static void line_loop(const vec2 *p, int n)
	{
		// gs_render_start(true) は描いたあと頂点バッファを捨てるが、「使用中」の印が残ったままになる。
		// そのあと頂点バッファを使わずに描く処理(動画ソースの色変換など)が捨てた物を使って OBS が落ちていた(12/12)。
		// 使い回しの頂点バッファ(false)で描き、最後に「使用中」を外しておく
		gs_render_start(false);
		for (int i = 0; i <= n; i++)
			gs_vertex2f(p[i % n].x, p[i % n].y);
		gs_render_stop(GS_LINESTRIP);
		gs_load_vertexbuffer(nullptr);
	}

	static void draw(void *data, uint32_t cx, uint32_t cy)
	{
		auto *self = static_cast<Preview *>(data);
		obs_canvas_t *c = canvas_ref();
		const float s = std::min((float)cx / H_WIDTH, (float)cy / H_HEIGHT);
		const int w = (int)(H_WIDTH * s), h = (int)(H_HEIGHT * s);
		const int ox = ((int)cx - w) / 2, oy = ((int)cy - h) / 2;

		gs_viewport_push();
		gs_projection_push();
		gs_ortho(0.0f, (float)H_WIDTH, 0.0f, (float)H_HEIGHT, -100.0f, 100.0f);
		gs_set_viewport(ox, oy, w, h);

		gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
		gs_eparam_t *color = gs_effect_get_param_by_name(solid, "color");
		// 横画面の地(黒)
		vec4 black;
		vec4_set(&black, 0.0f, 0.0f, 0.0f, 1.0f);
		gs_effect_set_vec4(color, &black);
		while (gs_effect_loop(solid, "Solid"))
			gs_draw_sprite(nullptr, 0, H_WIDTH, H_HEIGHT);

		if (c) {
			obs_render_canvas_texture(c);
			obs_canvas_release(c);
		}

		Box b;
		bool has;
		{
			std::lock_guard<std::mutex> lock(self->selMutex);
			has = self->hasSel;
			b = self->sel;
		}
		if (has) {
			vec4 red;
			vec4_set(&red, 1.0f, 0.2f, 0.2f, 1.0f);
			gs_effect_set_vec4(color, &red);
			const float hs = 6.0f / std::max(s, 0.01f); // 四すみの印の大きさ(画面で約12px)
			while (gs_effect_loop(solid, "Solid")) {
				line_loop(b.p, 4);
				for (const vec2 &p : b.p) {
					vec2 q[4];
					vec2_set(&q[0], p.x - hs, p.y - hs);
					vec2_set(&q[1], p.x + hs, p.y - hs);
					vec2_set(&q[2], p.x + hs, p.y + hs);
					vec2_set(&q[3], p.x - hs, p.y + hs);
					line_loop(q, 4);
				}
			}
		}

		gs_projection_pop();
		gs_viewport_pop();
	}
};

// ---- 横画面パネル ----

class HDock : public QWidget {
public:
	explicit HDock(QWidget *parent = nullptr) : QWidget(parent)
	{
		preview = new Preview;
		auto *title = new QLabel(QString("横画面 %1×%2 — 横のサイトに送る画面です").arg(H_WIDTH).arg(H_HEIGHT));

		sceneList = new QListWidget;
		sourceList = new QListWidget;
		auto *sceneBox = new QVBoxLayout;
		sceneBox->addWidget(new QLabel("横のシーン"));
		sceneBox->addWidget(sceneList, 1);
		sceneBox->addLayout(button_row({{"＋", "シーンを足す", [this]() { add_scene(); }},
						{"－", "シーンを消す", [this]() { remove_scene(); }},
						{"名前", "名前を変える", [this]() { rename_scene(); }}}));
		auto *sourceBox = new QVBoxLayout;
		sourceBox->addWidget(new QLabel("ソース(上ほど手前)"));
		sourceBox->addWidget(sourceList, 1);
		addButton = nullptr;
		sourceBox->addLayout(button_row({{"＋", "ソースを足す", [this]() { add_source_menu(); }},
						 {"－", "ソースを外す", [this]() { remove_item(); }},
						 {"▲", "手前へ", [this]() { move_item(OBS_ORDER_MOVE_UP); }},
						 {"▼", "奥へ", [this]() { move_item(OBS_ORDER_MOVE_DOWN); }},
						 {"⚙", "プロパティ", [this]() { open_props(); }}}));

		auto *lists = new QHBoxLayout;
		lists->addLayout(sceneBox, 1);
		lists->addLayout(sourceBox, 2);

		auto *box = new QVBoxLayout(this);
		box->addWidget(title);
		box->addWidget(preview, 3);
		box->addLayout(lists, 2);

		connect(sceneList, &QListWidget::currentRowChanged, [this](int) {
			if (refreshing)
				return;
			auto *it = sceneList->currentItem();
			obs_canvas_t *c = canvas_ref();
			if (c && it)
				set_current_scene(c, it->text().toStdString());
			obs_canvas_release(c);
			select_item(nullptr);
			refresh_sources();
		});
		connect(sceneList, &QListWidget::itemDoubleClicked, [this](QListWidgetItem *) { rename_scene(); });
		connect(sourceList, &QListWidget::currentRowChanged, [this](int row) {
			if (refreshing)
				return;
			select_item(row >= 0 && row < (int)rowItems.size() ? rowItems[row] : nullptr);
		});
		connect(sourceList, &QListWidget::itemChanged, [this](QListWidgetItem *it) {
			if (refreshing)
				return;
			int row = sourceList->row(it);
			if (row >= 0 && row < (int)rowItems.size())
				obs_sceneitem_set_visible(rowItems[row], it->checkState() == Qt::Checked);
		});
		connect(sourceList, &QListWidget::itemDoubleClicked, [this](QListWidgetItem *) { open_props(); });
		// ドラッグで並び替え(上ほど手前)
		sourceList->setDragDropMode(QAbstractItemView::InternalMove);
		sourceList->setDefaultDropAction(Qt::MoveAction);
		connect(sourceList->model(), &QAbstractItemModel::rowsMoved,
			[this](const QModelIndex &, int start, int, const QModelIndex &, int dest) {
				if (refreshing || start < 0 || start >= (int)rowItems.size())
					return;
				const int n = (int)rowItems.size();
				const int newRow = dest > start ? dest - 1 : dest;
				obs_sceneitem_t *item = rowItems[start];
				obs_sceneitem_addref(item);
				// 一覧を作り直すのは、Qt がドラッグの処理を終えてから
				QTimer::singleShot(0, this, [this, item, n, newRow]() {
					obs_sceneitem_set_order_position(item, n - 1 - std::clamp(newRow, 0, n - 1));
					select_item(item);
					obs_sceneitem_release(item);
					refresh_sources();
				});
			});

		preview->onPress = [this](QMouseEvent *e) { press(e); };
		preview->onMove = [this](QMouseEvent *e) { drag(e); };
		preview->onRelease = [this](QMouseEvent *) { mode = Mode::None; };
		preview->onMenu = [this](QMouseEvent *e) { item_menu(e); };

		// ソースの中身が変わった時(大きさが変わる等)も枠を合わせる
		auto *timer = new QTimer(this);
		connect(timer, &QTimer::timeout, [this]() {
			update_selection_box();
			refresh_sources_if_changed();
		});
		timer->start(200);
	}

	~HDock() override { clear_rows(); }

	void reload()
	{
		select_item(nullptr);
		refresh_scenes();
		// 開発中の自動テスト用(この環境変数があるときだけ、読み込んだら最初のソースを選ぶ)
		if (getenv("KANTAN_SIMULCAST_TEST_SELECT") && !rowItems.empty())
			select_item(rowItems[0]);
	}

	void clear()
	{
		select_item(nullptr);
		clear_rows();
		refreshing = true;
		sceneList->clear();
		sourceList->clear();
		refreshing = false;
	}

private:
	enum class Mode { None, Move, Resize };

	Preview *preview;
	QListWidget *sceneList, *sourceList;
	QToolButton *addButton;
	bool refreshing = false;
	std::vector<obs_sceneitem_t *> rowItems; // 一覧の行(上=手前)。参照を持つ
	std::string rowSignature;
	obs_sceneitem_t *selected = nullptr; // 参照を持つ

	Mode mode = Mode::None;
	float startX = 0, startY = 0;
	vec2 startPos, startScale, startBounds;
	float fixX = 0, fixY = 0, startW = 1, startH = 1;
	int corner = -1;

	struct Btn {
		const char *text, *tip;
		std::function<void()> fn;
	};

	QHBoxLayout *button_row(std::initializer_list<Btn> btns)
	{
		auto *row = new QHBoxLayout;
		for (const Btn &b : btns) {
			auto *tb = new QToolButton;
			tb->setText(b.text);
			tb->setToolTip(b.tip);
			auto fn = b.fn;
			connect(tb, &QToolButton::clicked, [fn]() { fn(); });
			row->addWidget(tb);
		}
		row->addStretch(1);
		return row;
	}

	obs_scene_t *current_scene()
	{
		obs_canvas_t *c = canvas_ref();
		if (!c)
			return nullptr;
		obs_source_t *s = obs_canvas_get_channel(c, 0);
		obs_canvas_release(c);
		obs_scene_t *scene = obs_scene_from_source(s);
		if (scene)
			obs_scene_get_ref(scene);
		obs_source_release(s);
		return scene;
	}

	// ---- シーン ----

	void refresh_scenes()
	{
		obs_canvas_t *c = canvas_ref();
		refreshing = true;
		sceneList->clear();
		if (c) {
			std::string cur = current_scene_name(c);
			for (const std::string &n : scene_names(c)) {
				sceneList->addItem(QString::fromStdString(n));
				if (n == cur)
					sceneList->setCurrentRow(sceneList->count() - 1);
			}
			obs_canvas_release(c);
		}
		refreshing = false;
		refresh_sources();
	}

	void add_scene()
	{
		obs_canvas_t *c = canvas_ref();
		if (!c)
			return;
		bool ok = false;
		QString name = QInputDialog::getText(this, "シーンを足す", "シーンの名前", QLineEdit::Normal,
						     QString("横シーン %1").arg(sceneList->count() + 1), &ok);
		if (ok && !name.trimmed().isEmpty()) {
			std::string n = name.trimmed().toStdString();
			obs_scene_t *exists = obs_canvas_get_scene_by_name(c, n.c_str());
			if (exists) {
				obs_scene_release(exists);
				QMessageBox::warning(this, "シーンを足す", "同じ名前のシーンがあります");
			} else {
				obs_scene_t *s = obs_canvas_scene_create(c, n.c_str());
				obs_scene_release(s);
				set_current_scene(c, n);
			}
		}
		obs_canvas_release(c);
		refresh_scenes();
	}

	void remove_scene()
	{
		obs_canvas_t *c = canvas_ref();
		if (!c)
			return;
		auto names = scene_names(c);
		auto *it = sceneList->currentItem();
		if (!it || names.size() <= 1) {
			obs_canvas_release(c);
			QMessageBox::information(this, "シーンを消す", "横のシーンは最低1つ必要です");
			return;
		}
		if (QMessageBox::question(this, "シーンを消す", QString("「%1」を消しますか?").arg(it->text())) !=
		    QMessageBox::Yes) {
			obs_canvas_release(c);
			return;
		}
		std::string n = it->text().toStdString();
		select_item(nullptr);
		clear_rows();
		obs_scene_t *s = obs_canvas_get_scene_by_name(c, n.c_str());
		if (s) {
			if (current_scene_name(c) == n) {
				for (const std::string &o : names)
					if (o != n) {
						set_current_scene(c, o);
						break;
					}
			}
			obs_source_remove(obs_scene_get_source(s));
			obs_canvas_scene_remove(s);
			obs_scene_release(s);
		}
		obs_canvas_release(c);
		refresh_scenes();
	}

	void rename_scene()
	{
		obs_canvas_t *c = canvas_ref();
		auto *it = sceneList->currentItem();
		if (!c || !it) {
			obs_canvas_release(c);
			return;
		}
		bool ok = false;
		QString name = QInputDialog::getText(this, "名前を変える", "シーンの名前", QLineEdit::Normal, it->text(), &ok);
		if (ok && !name.trimmed().isEmpty() && name.trimmed() != it->text()) {
			obs_source_t *src = obs_canvas_get_source_by_name(c, it->text().toUtf8().constData());
			obs_source_t *dup = obs_canvas_get_source_by_name(c, name.trimmed().toUtf8().constData());
			if (dup)
				QMessageBox::warning(this, "名前を変える", "同じ名前のシーンがあります");
			else if (src)
				obs_source_set_name(src, name.trimmed().toUtf8().constData());
			obs_source_release(dup);
			obs_source_release(src);
		}
		obs_canvas_release(c);
		refresh_scenes();
	}

	// ---- ソース一覧 ----

	void clear_rows()
	{
		for (obs_sceneitem_t *i : rowItems)
			obs_sceneitem_release(i);
		rowItems.clear();
		rowSignature.clear();
	}

	static std::vector<obs_sceneitem_t *> items_top_first(obs_scene_t *scene)
	{
		std::vector<obs_sceneitem_t *> v;
		if (!scene)
			return v;
		obs_scene_enum_items(
			scene,
			[](obs_scene_t *, obs_sceneitem_t *item, void *p) {
				obs_sceneitem_addref(item);
				static_cast<std::vector<obs_sceneitem_t *> *>(p)->push_back(item);
				return true;
			},
			&v);
		std::reverse(v.begin(), v.end());
		return v;
	}

	static std::string signature(const std::vector<obs_sceneitem_t *> &v)
	{
		std::string s;
		for (obs_sceneitem_t *i : v) {
			s += std::to_string(obs_sceneitem_get_id(i));
			s += obs_sceneitem_visible(i) ? "+" : "-";
			s += obs_source_get_name(obs_sceneitem_get_source(i));
			s += "|";
		}
		return s;
	}

	void refresh_sources()
	{
		obs_scene_t *scene = current_scene();
		auto items = items_top_first(scene);
		obs_scene_release(scene);

		refreshing = true;
		clear_rows();
		sourceList->clear();
		int selRow = -1;
		for (obs_sceneitem_t *i : items) {
			auto *row = new QListWidgetItem(QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(i))));
			row->setFlags(row->flags() | Qt::ItemIsUserCheckable);
			row->setCheckState(obs_sceneitem_visible(i) ? Qt::Checked : Qt::Unchecked);
			sourceList->addItem(row);
			if (i == selected)
				selRow = sourceList->count() - 1;
		}
		rowItems = items;
		rowSignature = signature(items);
		sourceList->setCurrentRow(selRow);
		refreshing = false;
	}

	void refresh_sources_if_changed()
	{
		obs_scene_t *scene = current_scene();
		auto items = items_top_first(scene);
		obs_scene_release(scene);
		bool changed = signature(items) != rowSignature;
		for (obs_sceneitem_t *i : items)
			obs_sceneitem_release(i);
		if (changed)
			refresh_sources();
	}

	void select_item(obs_sceneitem_t *item)
	{
		if (item == selected)
			return;
		if (item)
			obs_sceneitem_addref(item);
		obs_sceneitem_release(selected);
		selected = item;
		update_selection_box();
		refreshing = true;
		int row = -1;
		for (size_t r = 0; r < rowItems.size(); r++)
			if (rowItems[r] == item)
				row = (int)r;
		sourceList->setCurrentRow(row);
		refreshing = false;
	}

	void update_selection_box()
	{
		if (selected && obs_sceneitem_get_scene(selected)) {
			Box b = item_box(selected);
			preview->set_selection(&b);
		} else {
			preview->set_selection(nullptr);
		}
	}

	void add_item_from(obs_source_t *src)
	{
		obs_scene_t *scene = current_scene();
		if (!scene || !src) {
			obs_scene_release(scene);
			return;
		}
		obs_sceneitem_t *item = obs_scene_add(scene, src);
		if (item) {
			// 大きいもの(縦の画面など)は横画面に収める
			uint32_t w = obs_source_get_width(src), h = obs_source_get_height(src);
			if (w > H_WIDTH || h > H_HEIGHT)
				fit_to_screen(item);
		}
		obs_scene_release(scene);
		refresh_sources();
		select_item(item);
	}

	void add_source_menu()
	{
		QMenu menu(this);

		QMenu *scenes = menu.addMenu("OBS(縦)のシーンを丸ごと入れる");
		struct obs_frontend_source_list list = {};
		obs_frontend_get_scenes(&list);
		for (size_t i = 0; i < list.sources.num; i++) {
			QString n = QString::fromUtf8(obs_source_get_name(list.sources.array[i]));
			scenes->addAction(n, [this, n]() {
				obs_source_t *s = obs_get_source_by_name(n.toUtf8().constData());
				add_item_from(s);
				obs_source_release(s);
			});
		}
		obs_frontend_source_list_free(&list);

		QMenu *existing = menu.addMenu("OBSにあるソースを使う");
		std::vector<std::string> names;
		obs_enum_sources(
			[](void *p, obs_source_t *s) {
				if (obs_source_get_type(s) == OBS_SOURCE_TYPE_INPUT)
					static_cast<std::vector<std::string> *>(p)->push_back(obs_source_get_name(s));
				return true;
			},
			&names);
		std::sort(names.begin(), names.end());
		for (const std::string &n : names) {
			QString qn = QString::fromStdString(n);
			existing->addAction(qn, [this, qn]() {
				obs_source_t *s = obs_get_source_by_name(qn.toUtf8().constData());
				add_item_from(s);
				obs_source_release(s);
			});
		}
		if (names.empty())
			existing->setEnabled(false);

		QMenu *create = menu.addMenu("新しく作る");
		const char *id = nullptr;
		std::vector<std::pair<QString, std::string>> types;
		for (size_t i = 0; obs_enum_input_types(i, &id); i++) {
			uint32_t caps = obs_get_source_output_flags(id);
			if (caps & (OBS_SOURCE_CAP_DISABLED | OBS_SOURCE_DEPRECATED))
				continue;
			const char *dn = obs_source_get_display_name(id);
			if (dn && *dn)
				types.push_back({QString::fromUtf8(dn), id});
		}
		std::sort(types.begin(), types.end());
		for (const auto &t : types) {
			QString dn = t.first;
			std::string tid = t.second;
			create->addAction(dn, [this, dn, tid]() { create_source(tid, dn); });
		}

		menu.exec(QCursor::pos());
	}

	void create_source(const std::string &id, const QString &displayName)
	{
		bool ok = false;
		QString name = QInputDialog::getText(this, "新しく作る", "ソースの名前", QLineEdit::Normal, displayName, &ok);
		if (!ok || name.trimmed().isEmpty())
			return;
		std::string n = name.trimmed().toStdString();
		obs_source_t *dup = obs_get_source_by_name(n.c_str());
		if (dup) {
			obs_source_release(dup);
			QMessageBox::warning(this, "新しく作る", "同じ名前のソースがあります");
			return;
		}
		obs_source_t *src = obs_source_create(id.c_str(), n.c_str(), nullptr, nullptr);
		if (!src)
			return;
		add_item_from(src);
		obs_frontend_open_source_properties(src);
		obs_source_release(src);
	}

	void remove_item()
	{
		if (!selected)
			return;
		obs_sceneitem_t *item = selected;
		obs_sceneitem_addref(item);
		select_item(nullptr);
		obs_sceneitem_remove(item);
		obs_sceneitem_release(item);
		refresh_sources();
	}

	void move_item(enum obs_order_movement m)
	{
		if (!selected)
			return;
		obs_sceneitem_set_order(selected, m);
		refresh_sources();
	}

	void open_props()
	{
		if (selected)
			obs_frontend_open_source_properties(obs_sceneitem_get_source(selected));
	}

	// ---- プレビューの操作 ----

	obs_sceneitem_t *hit(float x, float y)
	{
		for (obs_sceneitem_t *i : rowItems) // 手前から
			if (obs_sceneitem_visible(i) && !obs_sceneitem_locked(i) && inside(item_box(i), x, y))
				return i;
		return nullptr;
	}

	void press(QMouseEvent *e)
	{
		float x, y;
		if (!preview->to_canvas(e->position(), x, y))
			return;
		const float grab = preview->canvas_len(10.0f);

		// 選んでいるアイテムの四すみ → 大きさを変える
		if (selected && obs_sceneitem_get_rot(selected) == 0.0f) {
			Box b = item_box(selected);
			for (int k = 0; k < 4; k++) {
				if (std::fabs(b.p[k].x - x) <= grab && std::fabs(b.p[k].y - y) <= grab) {
					normalize_top_left(selected);
					float x0, y0, x1, y1;
					bounds_of(item_box(selected), x0, y0, x1, y1);
					startW = std::max(1.0f, x1 - x0);
					startH = std::max(1.0f, y1 - y0);
					// 反対のすみを動かさない
					fixX = (k == 0 || k == 3) ? x1 : x0;
					fixY = (k == 0 || k == 1) ? y1 : y0;
					corner = k;
					obs_sceneitem_get_scale(selected, &startScale);
					obs_sceneitem_get_bounds(selected, &startBounds);
					mode = Mode::Resize;
					return;
				}
			}
		}

		obs_sceneitem_t *item = hit(x, y);
		select_item(item);
		if (item) {
			normalize_top_left(item);
			obs_sceneitem_get_pos(item, &startPos);
			startX = x;
			startY = y;
			mode = Mode::Move;
		} else {
			mode = Mode::None;
		}
	}

	void drag(QMouseEvent *e)
	{
		if (mode == Mode::None || !selected || !(e->buttons() & Qt::LeftButton))
			return;
		float x, y;
		if (!preview->to_canvas(e->position(), x, y))
			return;

		if (mode == Mode::Move) {
			vec2 pos = {startPos.x + (x - startX), startPos.y + (y - startY)};
			// 画面の端に近ければ吸い付ける
			const float snap = preview->canvas_len(8.0f);
			float x0, y0, x1, y1;
			obs_sceneitem_set_pos(selected, &pos);
			bounds_of(item_box(selected), x0, y0, x1, y1);
			if (std::fabs(x0) < snap)
				pos.x -= x0;
			else if (std::fabs(x1 - H_WIDTH) < snap)
				pos.x -= x1 - H_WIDTH;
			if (std::fabs(y0) < snap)
				pos.y -= y0;
			else if (std::fabs(y1 - H_HEIGHT) < snap)
				pos.y -= y1 - H_HEIGHT;
			obs_sceneitem_set_pos(selected, &pos);
		} else if (mode == Mode::Resize) {
			// 縦横の比率は保つ。Shift を押している時だけ自由に
			float fw = std::fabs(x - fixX) / startW;
			float fh = std::fabs(y - fixY) / startH;
			const bool free = e->modifiers() & Qt::ShiftModifier;
			if (!free)
				fw = fh = std::max(fw, fh);
			fw = std::max(fw, 0.02f);
			fh = std::max(fh, 0.02f);
			const float nw = startW * fw, nh = startH * fh;
			vec2 pos = {(corner == 0 || corner == 3) ? fixX - nw : fixX, (corner == 0 || corner == 1) ? fixY - nh : fixY};
			if (obs_sceneitem_get_bounds_type(selected) == OBS_BOUNDS_NONE) {
				vec2 sc = {startScale.x * fw, startScale.y * fh};
				obs_sceneitem_set_scale(selected, &sc);
			} else {
				vec2 bo = {startBounds.x * fw, startBounds.y * fh};
				obs_sceneitem_set_bounds(selected, &bo);
			}
			obs_sceneitem_set_pos(selected, &pos);
		}
		update_selection_box();
	}

	void item_menu(QMouseEvent *e)
	{
		float x, y;
		if (!preview->to_canvas(e->position(), x, y))
			return;
		obs_sceneitem_t *item = hit(x, y);
		if (item)
			select_item(item);
		QMenu menu(this);
		menu.addAction("ソースを足す…", [this]() { add_source_menu(); });
		if (selected) {
			menu.addSeparator();
			menu.addAction("画面いっぱいに合わせる", [this]() {
				fit_to_screen(selected);
				update_selection_box();
			});
			menu.addAction("いちばん手前へ", [this]() { move_item(OBS_ORDER_MOVE_TOP); });
			menu.addAction("いちばん奥へ", [this]() { move_item(OBS_ORDER_MOVE_BOTTOM); });
			menu.addAction("プロパティ", [this]() { open_props(); });
			menu.addAction("フィルタ", [this]() {
				if (selected)
					obs_frontend_open_source_filters(obs_sceneitem_get_source(selected));
			});
			menu.addSeparator();
			menu.addAction("このシーンから外す", [this]() { remove_item(); });
		}
		menu.exec(e->globalPosition().toPoint());
	}
};

HDock *g_dock = nullptr;

void on_event(enum obs_frontend_event event, void *)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		ensure_canvas();
		if (g_dock)
			g_dock->reload();
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
	case OBS_FRONTEND_EVENT_EXIT:
		if (g_dock)
			g_dock->clear();
		drop_canvas();
		break;
	default:
		break;
	}
}

void on_save(obs_data_t *save_data, bool saving, void *)
{
	if (saving) {
		obs_canvas_t *c = canvas_ref();
		obs_data_t *o = obs_data_create();
		obs_data_set_string(o, "hscene", c ? current_scene_name(c).c_str() : "");
		obs_data_set_obj(save_data, SAVE_KEY, o);
		obs_data_release(o);
		obs_canvas_release(c);
	} else {
		obs_data_t *o = obs_data_get_obj(save_data, SAVE_KEY);
		g_pendingScene = o ? obs_data_get_string(o, "hscene") : "";
		obs_data_release(o);
	}
}

} // namespace

obs_canvas_t *hcanvas_get()
{
	return canvas_ref();
}

video_t *hcanvas_video()
{
	obs_canvas_t *c = canvas_ref();
	video_t *v = c ? obs_canvas_get_video(c) : nullptr;
	obs_canvas_release(c);
	return v;
}

std::vector<std::string> hcanvas_scene_names()
{
	obs_canvas_t *c = canvas_ref();
	std::vector<std::string> names = c ? scene_names(c) : std::vector<std::string>();
	obs_canvas_release(c);
	return names;
}

obs_source_t *hcanvas_current_source()
{
	obs_canvas_t *c = canvas_ref();
	obs_source_t *s = c ? obs_canvas_get_channel(c, 0) : nullptr;
	obs_canvas_release(c);
	return s;
}

obs_source_t *hcanvas_scene_source(const char *name)
{
	obs_canvas_t *c = canvas_ref();
	obs_scene_t *scene = c ? obs_canvas_get_scene_by_name(c, name) : nullptr;
	obs_source_t *src = scene ? obs_source_get_ref(obs_scene_get_source(scene)) : nullptr;
	obs_scene_release(scene);
	obs_canvas_release(c);
	return src;
}

void hcanvas_show_dock()
{
	if (!g_dock)
		return;
	if (auto *d = qobject_cast<QDockWidget *>(g_dock->parentWidget())) {
		d->setVisible(true);
		d->raise();
	}
}

void hcanvas_set_cleanup_callback(void (*cb)(void *), void *data)
{
	g_cleanupCb = cb;
	g_cleanupData = data;
}

void hcanvas_load()
{
	g_dock = new HDock();
	if (!obs_frontend_add_dock_by_id("kantan-simulcast-horizontal", "横画面(かんたん同時配信)", g_dock)) {
		delete g_dock;
		g_dock = nullptr;
	}
	obs_frontend_add_event_callback(on_event, nullptr);
	obs_frontend_add_save_callback(on_save, nullptr);
}

void hcanvas_unload()
{
	obs_frontend_remove_event_callback(on_event, nullptr);
	obs_frontend_remove_save_callback(on_save, nullptr);
	drop_canvas();
}

} // namespace kantan
