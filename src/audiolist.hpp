/*
かんたん同時配信 (Kantan Simulcast)
Copyright (C) 2026 Challenger
GPL-2.0-or-later (LICENSE を参照)
*/
#pragma once

#include <obs.h>

#include <QTimer>
#include <QWidget>

#include <functional>
#include <memory>
#include <string>
#include <vector>

class QLabel;
class QVBoxLayout;

namespace kantan {

// 選んだ画面で鳴る音の一覧(ミュート・メーター・音量)
class AudioList : public QWidget {
public:
	// scene: いま選んでいる画面(強い参照を返す。無ければ nullptr)
	explicit AudioList(std::function<obs_source_t *()> scene);
	~AudioList() override;

	void refresh(); // 一覧を今のシーンに合わせる
	void clear();   // シーンコレクションの切り替え・終了の前に、ソースから手を離す

protected:
	void showEvent(QShowEvent *e) override;
	void hideEvent(QHideEvent *e) override;

private:
	struct Row;
	void add_row(obs_source_t *source);
	void update_row(Row &r);

	std::function<obs_source_t *()> getScene;
	QVBoxLayout *rowsBox = nullptr;
	QLabel *empty = nullptr;
	std::vector<std::unique_ptr<Row>> rows;
	std::string signature;
	QTimer timer;
	int ticks = 0;
};

} // namespace kantan
