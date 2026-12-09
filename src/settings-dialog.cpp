/*
 * Tools > Video Proxy Generator: list of extra outputs + editor.
 */

#include "config.hpp"
#include "main-profile.hpp"
#include "properties-view.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <QAbstractSpinBox>
#include <QApplication>
#include <QCheckBox>
#include <QEvent>
#include <QComboBox>
#include <QFileDialog>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSpinBox>
#include <QSplitter>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

#define T(key) QString::fromUtf8(obs_module_text(key))

static QString utf8(const std::string &s)
{
	return QString::fromUtf8(s.c_str());
}

static std::string encoder_display_name(const std::string &id)
{
	const char *n = id.empty() ? nullptr : obs_encoder_get_display_name(id.c_str());
	return n ? n : id;
}

/* Encoder "same as recording" stands for: the recording's, or for a recording
 * without libobs encoders (Lossless / custom FFmpeg) our fallback. */
static std::string same_video_encoder(SyncTarget sync)
{
	if (GetMainProfileInfo(sync).raw())
		return RawMainFallbackVideoEncoder();
	return MainVideoEncoderId(sync);
}

/* Mouse-wheel over a number field must not change it (too easy to hit while
 * scrolling). Installed on the application but only acts inside `dialog`;
 * the ignored event goes on to the parent, so the page still scrolls. */
class WheelBlocker : public QObject {
public:
	explicit WheelBlocker(QWidget *dialog_) : QObject(dialog_), dialog(dialog_) {}

protected:
	bool eventFilter(QObject *obj, QEvent *event) override
	{
		if (event->type() == QEvent::Wheel) {
			auto *spin = qobject_cast<QAbstractSpinBox *>(obj);
			if (spin && spin->window() == dialog) {
				event->ignore();
				return true;
			}
		}
		return QObject::eventFilter(obj, event);
	}

private:
	QWidget *dialog;
};

class SettingsDialog : public QDialog {
public:
	explicit SettingsDialog(QWidget *parent);

private:
	PluginConfig work;
	int current = -1;

	QCheckBox *enabled_box = nullptr;
	QListWidget *list = nullptr;
	QScrollArea *scroll = nullptr;
	QPushButton *dup_btn = nullptr, *del_btn = nullptr, *up_btn = nullptr, *down_btn = nullptr;
	QLabel *error_label = nullptr;
	bool rebuild_pending = false;

	OutputConfig &Cur() { return work.outputs[(size_t)current]; }

	void FillList();
	void UpdateListItem(int row);
	void SelectRow(int row);
	void ScheduleEditorRebuild();
	void BuildEditor();
	QWidget *BuildVideoGroup(OutputConfig &c, const FormatInfo *fmt);
	QWidget *BuildAudioGroup(OutputConfig &c, const FormatInfo *fmt);
	void AddPreset(const std::string &id);
	void FitCodecsToFormat();
	bool Validate(QString &message, int &row);
	bool ApplyChanges();
	void UpdateButtons();
	void UpdateError();
};

/* ------------------------------------------------------------------------- */

SettingsDialog::SettingsDialog(QWidget *parent) : QDialog(parent), work(GlobalConfig())
{
	setWindowTitle(T("Settings.Title"));
	setAttribute(Qt::WA_DeleteOnClose);
	/* removed automatically when the dialog (its parent) is destroyed */
	qApp->installEventFilter(new WheelBlocker(this));
	resize(980, 720);

	auto *root = new QVBoxLayout(this);

	enabled_box = new QCheckBox(T("Settings.Enabled"));
	enabled_box->setChecked(work.enabled);
	connect(enabled_box, &QCheckBox::toggled, this, [this](bool on) { work.enabled = on; });
	root->addWidget(enabled_box);

	/* base folder of all outputs */
	{
		auto *row = new QHBoxLayout();
		auto *custom = new QCheckBox(T("Settings.CustomSaveDir"));
		custom->setChecked(work.custom_save_dir);
		auto *dir = new QLineEdit(utf8(work.save_dir));
		dir->setPlaceholderText(T("Settings.SaveDirPlaceholder"));
		auto *browse = new QPushButton(T("Settings.Browse"));
		row->addWidget(custom);
		row->addWidget(dir, 1);
		row->addWidget(browse);
		root->addLayout(row);
		auto *note = new QLabel(T("Settings.SaveDirNote"));
		note->setWordWrap(true);
		root->addWidget(note);
		connect(custom, &QCheckBox::toggled, this, [this](bool on) {
			work.custom_save_dir = on;
			ScheduleEditorRebuild(); // path preview
		});
		connect(dir, &QLineEdit::textEdited, this, [this](const QString &t) {
			work.save_dir = t.trimmed().toUtf8().constData();
			UpdateError();
		});
		connect(browse, &QPushButton::clicked, this, [this, dir] {
			QString d = QFileDialog::getExistingDirectory(this, T("Settings.CustomSaveDir"), dir->text());
			if (d.isEmpty())
				return;
			dir->setText(d);
			work.save_dir = d.toUtf8().constData();
			UpdateError();
			ScheduleEditorRebuild();
		});
	}

	auto *split = new QSplitter(Qt::Horizontal);
	root->addWidget(split, 1);

	/* left: outputs */
	auto *left = new QWidget();
	auto *lv = new QVBoxLayout(left);
	lv->setContentsMargins(0, 0, 0, 0);
	lv->addWidget(new QLabel(T("Settings.Outputs")));
	list = new QListWidget();
	lv->addWidget(list, 1);

	auto *btns = new QHBoxLayout();
	auto *add_btn = new QToolButton();
	add_btn->setText(T("Settings.Add"));
	add_btn->setPopupMode(QToolButton::InstantPopup);
	add_btn->setStyleSheet("QToolButton::menu-indicator { image: none; width: 0px; }");
	auto *add_menu = new QMenu(add_btn);
	connect(add_menu, &QMenu::aboutToShow, this, [this, add_menu] {
		add_menu->clear();
		uint32_t cx = 0, cy = 0;
		MainVideoSize(SyncTarget::Recording, cx, cy);
		const uint32_t long_side = cx > cy ? cx : cy;
		for (auto &p : Presets()) {
			if (long_side < p.min_source_long_side)
				continue; // offered only for sources big enough
			const std::string id = p.id;
			add_menu->addAction(T(p.text_key), this, [this, id] { AddPreset(id); });
		}
	});
	add_btn->setMenu(add_menu);
	btns->addWidget(add_btn);
	dup_btn = new QPushButton(T("Settings.Duplicate"));
	del_btn = new QPushButton(T("Settings.Remove"));
	up_btn = new QPushButton(T("Settings.MoveUp"));
	down_btn = new QPushButton(T("Settings.MoveDown"));
	btns->addWidget(dup_btn);
	btns->addWidget(del_btn);
	btns->addStretch();
	btns->addWidget(up_btn);
	btns->addWidget(down_btn);
	lv->addLayout(btns);
	split->addWidget(left);

	connect(dup_btn, &QPushButton::clicked, this, [this] {
		if (current < 0)
			return;
		OutputConfig c = Cur();
		c.name += " " + std::string(obs_module_text("Settings.CopySuffix"));
		work.outputs.insert(work.outputs.begin() + current + 1, c);
		FillList();
		SelectRow(current + 1);
	});
	connect(del_btn, &QPushButton::clicked, this, [this] {
		if (current < 0)
			return;
		work.outputs.erase(work.outputs.begin() + current);
		int row = current < (int)work.outputs.size() ? current : (int)work.outputs.size() - 1;
		current = -1;
		FillList();
		SelectRow(row);
	});
	auto move = [this](int delta) {
		int to = current + delta;
		if (current < 0 || to < 0 || to >= (int)work.outputs.size())
			return;
		std::swap(work.outputs[(size_t)current], work.outputs[(size_t)to]);
		FillList();
		SelectRow(to);
	};
	connect(up_btn, &QPushButton::clicked, this, [move] { move(-1); });
	connect(down_btn, &QPushButton::clicked, this, [move] { move(1); });

	connect(list, &QListWidget::currentRowChanged, this, [this](int row) {
		if (row == current)
			return;
		current = row;
		UpdateButtons();
		ScheduleEditorRebuild();
	});
	connect(list, &QListWidget::itemChanged, this, [this](QListWidgetItem *item) {
		int row = list->row(item);
		if (row < 0 || row >= (int)work.outputs.size())
			return;
		work.outputs[(size_t)row].enabled = item->checkState() == Qt::Checked;
	});

	/* right: editor */
	scroll = new QScrollArea();
	scroll->setWidgetResizable(true);
	split->addWidget(scroll);
	split->setStretchFactor(0, 0);
	split->setStretchFactor(1, 1);
	split->setSizes({260, 720});

	error_label = new QLabel();
	error_label->setStyleSheet("color: #e05050;");
	error_label->setWordWrap(true);
	root->addWidget(error_label);

	auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel | QDialogButtonBox::Apply);
	root->addWidget(box);
	connect(box, &QDialogButtonBox::accepted, this, [this] {
		if (ApplyChanges())
			accept();
	});
	connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
	connect(box->button(QDialogButtonBox::Apply), &QPushButton::clicked, this, [this] { ApplyChanges(); });

	FillList();
	int row = work.outputs.empty() ? -1 : 0;
	if (const char *env = getenv("OBS_PROXY_GENERATOR_OPEN_SETTINGS")) {
		int r = atoi(env);
		if (r >= 0 && r < (int)work.outputs.size())
			row = r;
	}
	SelectRow(row);
}

void SettingsDialog::FillList()
{
	QSignalBlocker block(list);
	list->clear();
	for (size_t i = 0; i < work.outputs.size(); i++) {
		auto *item = new QListWidgetItem();
		item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
		list->addItem(item);
		UpdateListItem((int)i);
	}
}

void SettingsDialog::UpdateListItem(int row)
{
	QListWidgetItem *item = list->item(row);
	if (!item)
		return;
	const OutputConfig &c = work.outputs[(size_t)row];
	QSignalBlocker block(list);
	QString text = utf8(c.name.empty() ? c.preset : c.name);
	if (c.sync == SyncTarget::Streaming)
		text += "  [" + T("Settings.SyncStream") + "]";
	item->setText(text);
	item->setCheckState(c.enabled ? Qt::Checked : Qt::Unchecked);
}

void SettingsDialog::SelectRow(int row)
{
	current = -1;
	list->setCurrentRow(row);
	current = row;
	/* Always rebuild: with row == -1 (last output removed) the old editor
	 * would otherwise stay on screen, bound to an output that is gone. */
	ScheduleEditorRebuild();
	UpdateButtons();
}

void SettingsDialog::UpdateButtons()
{
	const bool has = current >= 0;
	dup_btn->setEnabled(has);
	del_btn->setEnabled(has);
	up_btn->setEnabled(has && current > 0);
	down_btn->setEnabled(has && current + 1 < (int)work.outputs.size());
}

void SettingsDialog::AddPreset(const std::string &id)
{
	uint32_t cx = 0, cy = 0;
	MainVideoSize(SyncTarget::Recording, cx, cy);
	work.outputs.push_back(MakePreset(id, cx > cy ? cx : cy));
	FillList();
	SelectRow((int)work.outputs.size() - 1);
}

void SettingsDialog::ScheduleEditorRebuild()
{
	if (rebuild_pending)
		return;
	rebuild_pending = true;
	QPointer<SettingsDialog> self(this);
	QTimer::singleShot(0, this, [self] {
		if (!self)
			return;
		self->rebuild_pending = false;
		self->BuildEditor();
	});
}

/* ------------------------------------------------------------------------- */
/* Editor                                                                    */

static QSpinBox *side_spin(int value)
{
	auto *sb = new QSpinBox();
	sb->setRange(0, 16384);
	sb->setSingleStep(2);
	sb->setSpecialValueText(T("Settings.Auto"));
	sb->setSuffix(" px");
	sb->setValue(value);
	return sb;
}

void SettingsDialog::BuildEditor()
{
	const int scroll_pos = scroll->verticalScrollBar() ? scroll->verticalScrollBar()->value() : 0;
	QWidget *old = scroll->takeWidget();
	delete old;
	UpdateError();

	if (current < 0 || current >= (int)work.outputs.size()) {
		auto *l = new QLabel(T("Settings.NoOutput"));
		l->setAlignment(Qt::AlignCenter);
		scroll->setWidget(l);
		return;
	}

	OutputConfig &c = Cur();
	const MainProfileInfo main = GetMainProfileInfo(c.sync);
	const std::string fmt_id = c.format == "same" ? main.format : c.format;
	const FormatInfo *fmt = FindFormat(fmt_id);
	if (!fmt)
		fmt = FindFormat("mkv");

	auto *page = new QWidget();
	auto *v = new QVBoxLayout(page);

	/* general */
	auto *general = new QGroupBox(T("Settings.General"));
	auto *gf = new QFormLayout(general);

	auto *name = new QLineEdit(utf8(c.name));
	connect(name, &QLineEdit::textEdited, this, [this](const QString &t) {
		Cur().name = t.toUtf8().constData();
		UpdateListItem(current);
	});
	gf->addRow(T("Settings.Name"), name);

	auto *sync = new QComboBox();
	sync->addItem(T("Settings.SyncRecord"));
	sync->addItem(T("Settings.SyncStream"));
	sync->setCurrentIndex(c.sync == SyncTarget::Streaming ? 1 : 0);
	connect(sync, &QComboBox::currentIndexChanged, this, [this](int i) {
		Cur().sync = i == 1 ? SyncTarget::Streaming : SyncTarget::Recording; // auto tracks follow it
		UpdateListItem(current);
		ScheduleEditorRebuild();
	});
	gf->addRow(T("Settings.SyncTarget"), sync);

	auto *format = new QComboBox();
	{
		const FormatInfo *mf = FindFormat(main.format);
		format->addItem(T("Settings.SameAsRecording") + " (" + (mf ? QString::fromUtf8(mf->label) : "?") + ")",
				"same");
		for (auto &f : FormatTable()) {
			if (f.audio_only != !c.video)
				continue;
			format->addItem(QString::fromUtf8(f.label), f.id);
		}
		int idx = format->findData(utf8(c.format));
		format->setCurrentIndex(idx < 0 ? 0 : idx);
	}
	connect(format, &QComboBox::currentIndexChanged, this, [this, format](int) {
		Cur().format = format->currentData().toString().toUtf8().constData();
		FitCodecsToFormat();
		ScheduleEditorRebuild();
	});
	gf->addRow(T("Settings.Format"), format);

	auto *subdir = new QLineEdit(utf8(c.subdir));
	subdir->setPlaceholderText(T("Settings.SubdirNone"));
	auto *suffix = new QLineEdit(utf8(c.suffix));
	auto *preview = new QLabel();
	preview->setWordWrap(true);
	preview->setTextInteractionFlags(Qt::TextSelectableByMouse);
	auto update_preview = [this, preview, fmt] {
		const OutputConfig &cc = Cur();
		QString p = work.custom_save_dir && !work.save_dir.empty() ? utf8(work.save_dir)
									   : T("Settings.RecordingFolder");
		if (!cc.subdir.empty())
			p += "/" + utf8(cc.subdir);
		p += "/" + T("Settings.RecordingName") + utf8(cc.suffix);
		/* WAV/FLAC with several tracks: per-track files or one .mka */
		const uint32_t tracks = cc.EffectiveAudioTracks();
		const bool multi = !cc.video && cc.audio && cc.audio_codec != "same" && FormatSingleAudioTrack(*fmt) &&
				   (tracks & (tracks - 1)) != 0;
		if (multi && cc.audio_split_tracks)
			p += "_Track1, _Track2 ... ." + QString::fromUtf8(fmt->ext);
		else if (multi)
			p += ".mka";
		else
			p += "." + QString::fromUtf8(fmt->ext);
		preview->setText(p);
	};
	update_preview();
	connect(subdir, &QLineEdit::textEdited, this, [this, update_preview](const QString &t) {
		Cur().subdir = t.trimmed().toUtf8().constData();
		update_preview();
	});
	connect(suffix, &QLineEdit::textEdited, this, [this, update_preview](const QString &t) {
		Cur().suffix = t.toUtf8().constData();
		update_preview();
	});
	gf->addRow(T("Settings.Subdir"), subdir);
	gf->addRow(T("Settings.Suffix"), suffix);
	gf->addRow(T("Settings.SavePath"), preview);

	auto *split_row = new QWidget();
	auto *sh = new QHBoxLayout(split_row);
	sh->setContentsMargins(0, 0, 0, 0);
	/* Splitting would break frame-exact matching, so it is locked then
	 * (audio-only outputs have no such switch and may split). */
	const bool split_locked = c.video && c.exact;
	auto *split = new QCheckBox(T("Settings.Split"));
	split->setChecked(c.split && !split_locked);
	split->setEnabled(!split_locked);
	auto *split_mb = new QSpinBox();
	split_mb->setRange(16, 1024 * 1024);
	split_mb->setSuffix(" MB");
	split_mb->setValue((int)c.split_mb);
	split_mb->setEnabled(c.split && !split_locked);
	connect(split, &QCheckBox::toggled, this, [this, split_mb](bool on) {
		Cur().split = on;
		split_mb->setEnabled(on);
	});
	connect(split_mb, &QSpinBox::valueChanged, this, [this](int mb) { Cur().split_mb = mb; });
	sh->addWidget(split);
	sh->addWidget(split_mb);
	sh->addStretch();
	gf->addRow(T("Settings.SplitFile"), split_row);
	if (c.format == "wav") {
		auto *note = new QLabel(T("Settings.WavRf64Note"));
		note->setWordWrap(true);
		gf->addRow(QString(), note);
	}
	if (split_locked) {
		auto *note = new QLabel(T("Settings.SplitLocked"));
		note->setWordWrap(true);
		gf->addRow(QString(), note);
	}
	if (main.raw() && c.sync == SyncTarget::Recording) {
		auto *note = new QLabel(T(main.kind == MainKind::Lossless ? "Settings.RawLosslessNote" : "Settings.RawFFmpegNote"));
		note->setWordWrap(true);
		gf->addRow(note);
		const bool avi = main.kind == MainKind::Lossless || main.ff_format == "avi";
		if (main.to_url || !avi) {
			auto *warn = new QLabel(T(main.to_url ? "Settings.RawUrlWarning" : "Settings.RawCountNote"));
			if (main.to_url)
				warn->setStyleSheet("color: #e0a040;");
			warn->setWordWrap(true);
			gf->addRow(warn);
		}
	}
	if (main.split) {
		auto *warn = new QLabel(T("Settings.MainSplitWarning"));
		warn->setStyleSheet("color: #e0a040;");
		warn->setWordWrap(true);
		gf->addRow(warn);
	}

	v->addWidget(general);
	v->addWidget(BuildVideoGroup(c, fmt));
	v->addWidget(BuildAudioGroup(c, fmt));
	v->addStretch();

	scroll->setWidget(page);
	int pos = scroll_pos;
	if (const char *env = getenv("OBS_PROXY_GENERATOR_SCROLL")) // test hook
		pos = atoi(env);
	if (scroll->verticalScrollBar())
		QTimer::singleShot(0, this, [this, pos] { scroll->verticalScrollBar()->setValue(pos); });
}

QWidget *SettingsDialog::BuildVideoGroup(OutputConfig &c, const FormatInfo *fmt)
{
	auto *group = new QGroupBox(T("Settings.Video"));
	group->setCheckable(true);
	group->setChecked(c.video);
	connect(group, &QGroupBox::toggled, this, [this](bool on) {
		OutputConfig &cc = Cur();
		cc.video = on;
		/* keep the container sensible for the new kind of output */
		const FormatInfo *f = cc.format == "same" ? nullptr : FindFormat(cc.format);
		if (f && f->audio_only == on)
			cc.format = on ? "same" : "wav";
		if (!on && cc.format == "same")
			cc.format = "wav";
		FitCodecsToFormat();
		ScheduleEditorRebuild();
	});
	auto *f = new QFormLayout(group);
	if (!c.video) {
		auto *note = new QLabel(T("Settings.VideoDisabledNote"));
		note->setWordWrap(true);
		f->addRow(note);
		return group;
	}

	const MainProfileInfo main = GetMainProfileInfo(c.sync);
	const bool raw = main.raw();
	const std::string main_id = same_video_encoder(c.sync);
	auto *enc = new QComboBox();
	enc->addItem(T("Settings.SameAsRecording") + " (" +
			     (raw ? T("Settings.RawSameEncoder").arg(utf8(encoder_display_name(main_id)))
				  : utf8(encoder_display_name(main_id))) +
			     ")",
		     "same");
	{
		const char *id = nullptr;
		for (size_t i = 0; obs_enum_encoder_types(i, &id); i++) {
			if (obs_get_encoder_type(id) != OBS_ENCODER_VIDEO)
				continue;
			if (obs_get_encoder_caps(id) & (OBS_ENCODER_CAP_DEPRECATED | OBS_ENCODER_CAP_INTERNAL))
				continue;
			if (!FormatSupportsVideoCodec(*fmt, obs_get_encoder_codec(id)))
				continue;
			enc->addItem(utf8(encoder_display_name(id)), id);
		}
		int idx = enc->findData(utf8(c.video_encoder));
		if (idx < 0 && c.video_encoder != "same") {
			enc->addItem(utf8(c.video_encoder) + " (" + T("Settings.Unavailable") + ")", utf8(c.video_encoder));
			idx = enc->count() - 1;
		}
		enc->setCurrentIndex(idx < 0 ? 0 : idx);
	}
	connect(enc, &QComboBox::currentIndexChanged, this, [this, enc](int) {
		Cur().video_encoder = enc->currentData().toString().toUtf8().constData();
		ScheduleEditorRebuild();
	});
	f->addRow(T("Settings.VideoEncoder"), enc);

	const std::string eff_id = c.video_encoder == "same" ? main_id : c.video_encoder;
	if (c.video_encoder == "same" && main_id.empty()) {
		f->addRow(new QLabel(T("Settings.MainEncoderUnknown")));
	}
	if (!eff_id.empty() && !FormatSupportsVideoCodec(*fmt, obs_get_encoder_codec(eff_id.c_str()))) {
		auto *warn = new QLabel(T("Settings.CodecFormatMismatch"));
		warn->setStyleSheet("color: #e0a040;");
		warn->setWordWrap(true);
		f->addRow(warn);
	}

	auto *exact = new QCheckBox(T("Settings.Exact"));
	exact->setChecked(c.exact);
	connect(exact, &QCheckBox::toggled, this, [this](bool on) {
		Cur().exact = on;
		ScheduleEditorRebuild();
	});
	f->addRow(exact);
	/* Always visible: turning this off breaks use as a proxy. */
	auto *exact_note = new QLabel(T("Settings.ExactNote"));
	exact_note->setWordWrap(true);
	if (!c.exact)
		exact_note->setStyleSheet("color: #e0a040;");
	f->addRow(exact_note);

	/* GPU-path and CPU-path encoders see frames one frame apart */
	if (raw && !eff_id.empty() && EncoderUsesTexture(eff_id.c_str())) {
		/* the recording takes CPU frames: we always use the CPU path then */
		const std::string twin = CpuPathTwin(eff_id);
		auto *path_note = new QLabel(twin.empty() ? T("Settings.RawGpuWarn")
							  : T("Settings.RawPathSwitchNote")
								    .arg(utf8(encoder_display_name(twin))));
		if (twin.empty())
			path_note->setStyleSheet("color: #e0a040;");
		path_note->setWordWrap(true);
		f->addRow(path_note);
	} else if (!raw && c.exact && !eff_id.empty() && !main_id.empty()) {
		const bool main_tex = EncoderUsesTexture(main_id.c_str());
		const bool out_tex = EncoderUsesTexture(eff_id.c_str());
		QLabel *path_note = nullptr;
		if (out_tex && !main_tex) {
			const std::string twin = CpuPathTwin(eff_id);
			if (!twin.empty()) {
				path_note = new QLabel(T("Settings.PathSwitchNote").arg(utf8(encoder_display_name(twin))));
			} else {
				path_note = new QLabel(T("Settings.PathMismatchWarn"));
				path_note->setStyleSheet("color: #e0a040;");
			}
		} else if (!out_tex && main_tex) {
			path_note = new QLabel(T("Settings.PathMismatchWarn"));
			path_note->setStyleSheet("color: #e0a040;");
		}
		if (path_note) {
			path_note->setWordWrap(true);
			f->addRow(path_note);
		}
	}

	/* rescale */
	auto *rescale = new QCheckBox(T("Settings.Rescale"));
	rescale->setChecked(c.rescale);
	auto *long_side = side_spin(c.long_side);
	auto *short_side = side_spin(c.short_side);
	auto *filter = new QComboBox();
	filter->addItem(T("Settings.Scale.Bilinear"), "bilinear");
	filter->addItem(T("Settings.Scale.Area"), "area");
	filter->addItem(T("Settings.Scale.Bicubic"), "bicubic");
	filter->addItem(T("Settings.Scale.Lanczos"), "lanczos");
	filter->setCurrentIndex(std::max(0, filter->findData(utf8(c.scale_filter))));
	auto *res = new QLabel();
	auto update_res = [this, res, long_side, short_side, filter] {
		const OutputConfig &cc = Cur();
		long_side->setEnabled(cc.rescale);
		short_side->setEnabled(cc.rescale);
		filter->setEnabled(cc.rescale);
		uint32_t cx = 0, cy = 0, ox = 0, oy = 0;
		MainVideoSize(cc.sync, cx, cy);
		ComputeScaledSize(cc, cx, cy, ox, oy);
		res->setText(QString("%1x%2 → %3x%4").arg(cx).arg(cy).arg(ox).arg(oy));
		UpdateError();
	};
	connect(rescale, &QCheckBox::toggled, this, [this, update_res](bool on) {
		Cur().rescale = on;
		update_res();
	});
	connect(long_side, &QSpinBox::valueChanged, this, [this, update_res](int px) {
		Cur().long_side = px;
		update_res();
	});
	connect(short_side, &QSpinBox::valueChanged, this, [this, update_res](int px) {
		Cur().short_side = px;
		update_res();
	});
	connect(filter, &QComboBox::currentIndexChanged, this, [this, filter](int) {
		Cur().scale_filter = filter->currentData().toString().toUtf8().constData();
	});
	update_res();
	f->addRow(rescale);
	f->addRow(T("Settings.LongSide"), long_side);
	f->addRow(T("Settings.ShortSide"), short_side);
	f->addRow(T("Settings.ScaleFilter"), filter);
	f->addRow(T("Settings.Resolution"), res);

	/* encoder settings */
	if (!eff_id.empty() && EncoderRegistered(eff_id.c_str())) {
		auto *props_box = new QGroupBox(T("Settings.EncoderSettings"));
		auto *pv = new QVBoxLayout(props_box);
		if (c.exact) {
			auto *note = new QLabel(T("Settings.BFramesNote"));
			note->setWordWrap(true);
			pv->addWidget(note);
		}

		obs_data_t *settings = c.GetVideoSettings(eff_id.c_str());
		const std::string id_copy = eff_id;
		std::set<std::string> hidden;
		std::map<std::string, std::set<std::string>> disabled;
		if (c.exact) {
			/* B-frame count / B-frame reference mode mean nothing without
			 * B-frames; NVENC's "uhq" tuning would force them back. */
			hidden = {"bf", "bframes", "bframe_ref_mode"};
			disabled["tune"] = {"uhq"};
			LimitForExact(eff_id.c_str(), settings);
		}
		auto *view = new EncoderPropertiesView(
			eff_id.c_str(), settings, hidden,
			[this, settings, id_copy] { Cur().SetVideoSettings(id_copy.c_str(), settings); }, props_box,
			disabled);
		obs_data_release(settings);
		pv->addWidget(view);

		auto *reset = new QPushButton(T("Settings.ResetEncoder"));
		connect(reset, &QPushButton::clicked, this, [this, id_copy] {
			Cur().ResetVideoSettings(id_copy.c_str());
			ScheduleEditorRebuild();
		});
		auto *rh = new QHBoxLayout();
		rh->addStretch();
		rh->addWidget(reset);
		pv->addLayout(rh);
		f->addRow(props_box);
	}
	return group;
}

QWidget *SettingsDialog::BuildAudioGroup(OutputConfig &c, const FormatInfo *fmt)
{
	auto *group = new QGroupBox(T("Settings.Audio"));
	group->setCheckable(true);
	group->setChecked(c.audio);
	connect(group, &QGroupBox::toggled, this, [this](bool on) {
		Cur().audio = on;
		ScheduleEditorRebuild();
	});
	auto *f = new QFormLayout(group);
	if (!c.audio)
		return group;

	auto *codec = new QComboBox();
	codec->addItem(T("Settings.SameAsRecording"), "same");
	for (auto &ac : AudioCodecTable()) {
		if (!FormatSupportsAudioCodec(*fmt, ac.id))
			continue;
		if (!PickAudioEncoder(ac, "auto"))
			continue; // no encoder in this OBS
		codec->addItem(strchr(ac.label, '.') ? T(ac.label) : QString::fromUtf8(ac.label), ac.id);
	}
	int idx = codec->findData(utf8(c.audio_codec));
	if (idx < 0) {
		/* incompatible with the container now: show what will be used */
		auto *warn = new QLabel(T("Settings.AudioCodecMismatch").arg(DefaultAudioCodecForFormat(*fmt)));
		warn->setStyleSheet("color: #e0a040;");
		warn->setWordWrap(true);
		f->addRow(warn);
		idx = codec->findData(DefaultAudioCodecForFormat(*fmt));
	}
	codec->setCurrentIndex(idx < 0 ? 0 : idx);
	connect(codec, &QComboBox::currentIndexChanged, this, [this, codec](int) {
		OutputConfig &cc = Cur();
		cc.audio_codec = codec->currentData().toString().toUtf8().constData();
		cc.audio_encoder = "auto";
		if (cc.audio_codec == "opus")
			cc.audio_bitrate = 192;
		else if (cc.audio_codec == "aac")
			cc.audio_bitrate = 256;
		ScheduleEditorRebuild();
	});
	f->addRow(T("Settings.AudioCodec"), codec);

	const bool raw = GetMainProfileInfo(c.sync).raw();
	if (c.audio_codec == "same") {
		auto *note = new QLabel(T(raw ? "Settings.AudioSameRawNote" : "Settings.AudioSameNote"));
		note->setWordWrap(true);
		f->addRow(note);
		if (!raw)
			return group;
	}

	const std::string eff_codec = c.audio_codec == "same"
					      ? AudioCodecFromFFmpegName(GetMainProfileInfo(c.sync).ff_acodec)
					      : c.audio_codec;
	if (raw && eff_codec.rfind("pcm_", 0) != 0) {
		/* compressed packets cannot be cut: start at the nearest packet */
		auto *note = new QLabel(T("Settings.RawAudioStartNote"));
		note->setWordWrap(true);
		f->addRow(note);
	}

	const AudioCodecInfo *ac = c.audio_codec == "same" ? nullptr : FindAudioCodec(c.audio_codec);
	if (!ac && c.audio_codec != "same")
		return group;
	if (ac) {

	auto *enc = new QComboBox();
	if (ac->encoders.size() > 1) {
		const char *picked = PickAudioEncoder(*ac, "auto");
		enc->addItem(T("Settings.AutoSelect") + " (" + utf8(encoder_display_name(picked ? picked : "")) + ")",
			     "auto");
	}
	for (const char *e : ac->encoders) {
		if (EncoderRegistered(e))
			enc->addItem(utf8(encoder_display_name(e)), e);
	}
	enc->setCurrentIndex(std::max(0, enc->findData(utf8(c.audio_encoder))));
	connect(enc, &QComboBox::currentIndexChanged, this, [this, enc](int) {
		OutputConfig &cc = Cur();
		cc.audio_encoder = enc->currentData().toString().toUtf8().constData();
		if (cc.audio_codec == "aac") {
			/* VBR only exists for CoreAudio: switch to CBR automatically */
			if (!AacVbrUsable(cc.audio_encoder))
				cc.audio_rate_control = "cbr";
			const AudioCodecInfo *aac = FindAudioCodec("aac");
			const char *picked = aac ? PickAudioEncoder(*aac, cc.audio_encoder) : nullptr;
			cc.audio_bitrate = SnapAacBitrate(picked, cc.audio_bitrate);
		}
		ScheduleEditorRebuild();
	});
	f->addRow(T("Settings.AudioEncoder"), enc);

	if (ac->lossless) {
		f->addRow(new QLabel(T("Settings.LosslessNote")));
	} else {
		const bool aac = c.audio_codec == "aac";
		QWidget *bitrate = nullptr;
		if (aac) {
			const char *picked = PickAudioEncoder(*ac, c.audio_encoder);
			auto *combo = new QComboBox();
			for (int kbps : AacBitrateChoices(picked))
				combo->addItem(QString("%1 kbps").arg(kbps), kbps);
			const int snapped = SnapAacBitrate(picked, c.audio_bitrate);
			c.audio_bitrate = snapped;
			combo->setCurrentIndex(std::max(0, combo->findData(snapped)));
			connect(combo, &QComboBox::currentIndexChanged, this,
				[this, combo](int) { Cur().audio_bitrate = combo->currentData().toInt(); });
			bitrate = combo;
		} else {
			auto *spin = new QSpinBox();
			spin->setRange(6, 510);
			spin->setSingleStep(8);
			spin->setSuffix(" kbps");
			spin->setValue(c.audio_bitrate);
			connect(spin, &QSpinBox::valueChanged, this, [this](int kbps) { Cur().audio_bitrate = kbps; });
			bitrate = spin;
		}

		if (aac) {
			const bool vbr_ok = AacVbrUsable(c.audio_encoder);
			if (!vbr_ok)
				c.audio_rate_control = "cbr"; // VBR impossible with this encoder
			auto *rc = new QComboBox();
			rc->addItem(T("Settings.AacVbr"), "vbr");
			rc->addItem("CBR", "cbr");
			if (!vbr_ok) {
				auto *model = rc->model();
				model->setData(model->index(0, 0), 0, Qt::UserRole - 1); // disable VBR
				rc->setItemData(0, T(AacVbrAvailable() ? "Settings.AacVbrNeedsCoreAudio"
								      : "Settings.AacVbrUnavailable"),
						Qt::ToolTipRole);
			}
			rc->setCurrentIndex(c.audio_rate_control == "cbr" ? 1 : 0);
			connect(rc, &QComboBox::currentIndexChanged, this, [this, rc](int) {
				Cur().audio_rate_control = rc->currentData().toString().toUtf8().constData();
				ScheduleEditorRebuild();
			});
			f->addRow(T("Settings.RateControl"), rc);
			if (c.audio_rate_control != "cbr") {
				delete bitrate;
				auto *q = new QSpinBox();
				q->setRange(0, 127);
				q->setValue(c.audio_vbr_quality);
				q->setToolTip(T("Settings.VbrQualityTip"));
				connect(q, &QSpinBox::valueChanged, this, [this](int v) { Cur().audio_vbr_quality = v; });
				f->addRow(T("Settings.VbrQuality"), q);
			} else {
				f->addRow(T("Settings.Bitrate"), bitrate);
				if (!vbr_ok) {
					auto *note = new QLabel(T(AacVbrAvailable() ? "Settings.AacVbrNeedsCoreAudio"
										    : "Settings.AacVbrUnavailable"));
					note->setWordWrap(true);
					f->addRow(note);
				}
			}
		} else {
			f->addRow(T("Settings.Bitrate"), bitrate);
		}
	}

	} // codec settings

	auto *tracks_mode = new QComboBox();
	tracks_mode->addItem(T(c.sync == SyncTarget::Streaming ? "Settings.TracksAutoStream" : "Settings.TracksAutoRecord"),
			     true);
	tracks_mode->addItem(T("Settings.TracksManual"), false);
	tracks_mode->setCurrentIndex(c.audio_tracks_auto ? 0 : 1);
	connect(tracks_mode, &QComboBox::currentIndexChanged, this, [this, tracks_mode](int) {
		OutputConfig &cc = Cur();
		const bool to_auto = tracks_mode->currentData().toBool();
		if (!to_auto && cc.audio_tracks_auto)
			cc.audio_tracks = cc.EffectiveAudioTracks(); // start manual from what auto uses now
		cc.audio_tracks_auto = to_auto;
		ScheduleEditorRebuild();
	});
	f->addRow(T("Settings.AudioTracks"), tracks_mode);

	/* Auto: show (read-only) what the current profile gives. */
	const uint32_t shown = c.EffectiveAudioTracks();
	auto *tracks = new QWidget();
	auto *th = new QHBoxLayout(tracks);
	th->setContentsMargins(0, 0, 0, 0);
	for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
		auto *cb = new QCheckBox(QString::number(i + 1));
		cb->setChecked(shown & (1u << i));
		cb->setEnabled(!c.audio_tracks_auto);
		connect(cb, &QCheckBox::toggled, this, [this, i](bool on) {
			uint32_t &t = Cur().audio_tracks;
			t = on ? (t | (1u << i)) : (t & ~(1u << i));
			UpdateError();
		});
		th->addWidget(cb);
	}
	th->addStretch();
	f->addRow(QString(), tracks);
	if (c.audio_tracks_auto) {
		auto *note = new QLabel(T("Settings.TracksAutoNote"));
		note->setWordWrap(true);
		f->addRow(QString(), note);
	}

	/* WAV/FLAC can hold only one track. */
	if (!c.video && FormatSingleAudioTrack(*fmt)) {
		auto *multi = new QComboBox();
		multi->addItem(T("Settings.TracksSeparateFiles"), true);
		multi->addItem(T("Settings.TracksOneFile"), false);
		multi->setCurrentIndex(c.audio_split_tracks ? 0 : 1);
		connect(multi, &QComboBox::currentIndexChanged, this, [this, multi](int) {
			Cur().audio_split_tracks = multi->currentData().toBool();
			ScheduleEditorRebuild();
		});
		f->addRow(T("Settings.TracksMultiple"), multi);
		auto *note = new QLabel(T(c.audio_split_tracks ? "Settings.TracksSeparateNote" : "Settings.TracksOneFileNote"));
		note->setWordWrap(true);
		f->addRow(QString(), note);
	}
	return group;
}

/* When the container changes, keep only encoders it can hold (like OBS's own
 * settings): WebM always gets AV1 (hardware preferred) + Opus; otherwise an
 * incompatible choice goes back to "same as recording" when that fits, else
 * to the first compatible one. */
void SettingsDialog::FitCodecsToFormat()
{
	OutputConfig &c = Cur();
	const MainProfileInfo main = GetMainProfileInfo(c.sync);
	const FormatInfo *fmt = FindFormat(c.format == "same" ? main.format : c.format);
	if (!fmt)
		return;
	const bool webm = strcmp(fmt->id, "webm") == 0;

	if (c.video && !fmt->audio_only) {
		const std::string main_id = same_video_encoder(c.sync);
		const std::string eff = c.video_encoder == "same" ? main_id : c.video_encoder;
		const bool fits = !eff.empty() && FormatSupportsVideoCodec(*fmt, obs_get_encoder_codec(eff.c_str()));
		if (webm) {
			const std::string av1 = PreferredAv1Encoder();
			if (!av1.empty())
				c.video_encoder = av1;
		} else if (!fits) {
			if (!main_id.empty() && FormatSupportsVideoCodec(*fmt, obs_get_encoder_codec(main_id.c_str()))) {
				c.video_encoder = "same";
			} else {
				const char *id = nullptr;
				for (size_t i = 0; obs_enum_encoder_types(i, &id); i++) {
					if (obs_get_encoder_type(id) != OBS_ENCODER_VIDEO ||
					    (obs_get_encoder_caps(id) &
					     (OBS_ENCODER_CAP_DEPRECATED | OBS_ENCODER_CAP_INTERNAL)) ||
					    !FormatSupportsVideoCodec(*fmt, obs_get_encoder_codec(id)))
						continue;
					c.video_encoder = id;
					break;
				}
			}
		}
	}

	if (c.audio) {
		const std::string main_codec = MainAudioCodec(c.sync);
		auto set_codec = [&c](const char *codec) {
			c.audio_codec = codec;
			c.audio_encoder = "auto";
			c.audio_bitrate = strcmp(codec, "opus") == 0 ? 192 : 256;
		};
		if (webm) {
			set_codec("opus");
		} else {
			const std::string eff = c.audio_codec == "same" ? main_codec : c.audio_codec;
			if (!eff.empty() && !FormatSupportsAudioCodec(*fmt, eff.c_str())) {
				if (c.audio_codec != "same" && !main_codec.empty() &&
				    FormatSupportsAudioCodec(*fmt, main_codec.c_str())) {
					c.audio_codec = "same";
				} else {
					set_codec(DefaultAudioCodecForFormat(*fmt));
				}
			}
		}
	}
}

/* ------------------------------------------------------------------------- */

/* Without a subfolder and a suffix, an output with the recording's file
 * extension would get the recording's own file name. (At run time the
 * recording's path is avoided anyway; this keeps the names predictable.) */
static bool MayCollideWithRecording(const OutputConfig &c)
{
	if (c.format == "same")
		return true;
	if (c.sync != SyncTarget::Recording)
		return false;
	const FormatInfo *f = FindFormat(c.format);
	const FormatInfo *main = FindFormat(GetMainProfileInfo(SyncTarget::Recording).format);
	return f && main && strcmp(f->ext, main->ext) == 0;
}

bool SettingsDialog::Validate(QString &message, int &row)
{
	if (work.custom_save_dir && work.save_dir.empty()) {
		row = -1;
		message = T("Settings.Error.NoSaveDir");
		return false;
	}
	for (size_t i = 0; i < work.outputs.size(); i++) {
		const OutputConfig &c = work.outputs[i];
		const QString name = utf8(c.name);
		row = (int)i;
		if (!c.video && !c.audio) {
			message = T("Settings.Error.Nothing").arg(name);
			return false;
		}
		if (c.video && c.rescale && c.long_side <= 0 && c.short_side <= 0) {
			message = T("Settings.Error.BothAuto").arg(name);
			return false;
		}
		if (c.audio && c.audio_codec != "same" && !c.audio_tracks_auto && !c.audio_tracks) {
			message = T("Settings.Error.NoTracks").arg(name);
			return false;
		}
		if (c.video && c.subdir.empty() && c.suffix.empty() && MayCollideWithRecording(c)) {
			message = T("Settings.Error.SameName").arg(name);
			return false;
		}
	}
	row = -1;
	return true;
}

void SettingsDialog::UpdateError()
{
	QString msg;
	int row;
	Validate(msg, row);
	error_label->setText(msg);
}

bool SettingsDialog::ApplyChanges()
{
	QString msg;
	int row;
	if (!Validate(msg, row)) {
		if (row >= 0 && row != current)
			SelectRow(row);
		QMessageBox::warning(this, windowTitle(), msg);
		return false;
	}
	GlobalConfig() = work;
	GlobalConfig().Save();
	return true;
}

/* ------------------------------------------------------------------------- */

void OpenSettingsDialog()
{
	static QPointer<SettingsDialog> dialog;
	if (dialog) {
		dialog->raise();
		dialog->activateWindow();
		return;
	}
	auto *main = static_cast<QWidget *>(obs_frontend_get_main_window());
	dialog = new SettingsDialog(main);
	blog(LOG_INFO, "[obs-proxy-generator] settings dialog opened");
	dialog->show();
}
