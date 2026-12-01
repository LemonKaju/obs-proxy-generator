#include "properties-view.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

#include <cmath>
#include <cstring>

EncoderPropertiesView::EncoderPropertiesView(const char *encoder_id, obs_data_t *settings_,
					     std::set<std::string> hidden_, std::function<void()> on_changed_,
					     QWidget *parent, std::map<std::string, std::set<std::string>> disabled_values_)
	: QWidget(parent),
	  id(encoder_id),
	  settings(settings_),
	  hidden(std::move(hidden_)),
	  disabled_values(std::move(disabled_values_)),
	  on_changed(std::move(on_changed_))
{
	obs_data_addref(settings);
	outer = new QVBoxLayout(this);
	outer->setContentsMargins(0, 0, 0, 0);
	Rebuild();
}

EncoderPropertiesView::~EncoderPropertiesView()
{
	delete content;
	content = nullptr;
	obs_properties_destroy(props);
	obs_data_release(settings);
}

void EncoderPropertiesView::ScheduleRebuild()
{
	if (rebuild_pending)
		return;
	rebuild_pending = true;
	QPointer<EncoderPropertiesView> self(this);
	QTimer::singleShot(0, this, [self] {
		if (self) {
			self->rebuild_pending = false;
			self->Rebuild();
		}
	});
}

void EncoderPropertiesView::Rebuild()
{
	/* Widgets reference properties of the old set: drop them first. */
	delete content;
	content = nullptr;
	obs_properties_destroy(props);

	props = obs_get_encoder_properties(id.c_str());
	content = new QWidget(this);
	auto *form = new QFormLayout(content);
	form->setContentsMargins(0, 0, 0, 0);
	form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	if (props) {
		/* Runs every modified callback once, which sets visibility. */
		obs_properties_apply_settings(props, settings);
		AddProperties(props, form);
	}
	outer->addWidget(content);
}

void EncoderPropertiesView::AddProperties(obs_properties_t *ps, QFormLayout *form)
{
	for (obs_property_t *p = obs_properties_first(ps); p; obs_property_next(&p))
		AddProperty(p, form);
}

void EncoderPropertiesView::Changed(obs_property_t *prop)
{
	if (obs_property_modified(prop, settings))
		ScheduleRebuild();
	if (on_changed)
		on_changed();
}

static void select_list_item(QComboBox *combo, obs_property_t *prop, obs_data_t *settings, const char *name)
{
	const enum obs_combo_format fmt = obs_property_list_format(prop);
	const size_t n = obs_property_list_item_count(prop);
	for (size_t i = 0; i < n; i++) {
		bool match = false;
		switch (fmt) {
		case OBS_COMBO_FORMAT_INT:
			match = obs_property_list_item_int(prop, i) == obs_data_get_int(settings, name);
			break;
		case OBS_COMBO_FORMAT_FLOAT:
			match = std::fabs(obs_property_list_item_float(prop, i) - obs_data_get_double(settings, name)) <
				1e-9;
			break;
		case OBS_COMBO_FORMAT_STRING: {
			const char *v = obs_property_list_item_string(prop, i);
			match = v && strcmp(v, obs_data_get_string(settings, name)) == 0;
			break;
		}
		case OBS_COMBO_FORMAT_BOOL:
			match = obs_property_list_item_bool(prop, i) == obs_data_get_bool(settings, name);
			break;
		default:
			break;
		}
		if (match) {
			combo->setCurrentIndex((int)i);
			return;
		}
	}
	combo->setCurrentIndex(-1);
}

void EncoderPropertiesView::AddProperty(obs_property_t *prop, QFormLayout *form)
{
	const char *name = obs_property_name(prop);
	if (!obs_property_visible(prop) || (name && hidden.count(name)))
		return;

	const char *desc = obs_property_description(prop);
	const char *tip = obs_property_long_description(prop);
	const bool enabled = obs_property_enabled(prop);
	QWidget *w = nullptr;
	bool full_row = false;

	switch (obs_property_get_type(prop)) {
	case OBS_PROPERTY_BOOL: {
		auto *cb = new QCheckBox(QString::fromUtf8(desc ? desc : name));
		cb->setChecked(obs_data_get_bool(settings, name));
		QObject::connect(cb, &QCheckBox::toggled, this, [this, prop, name](bool on) {
			obs_data_set_bool(settings, name, on);
			Changed(prop);
		});
		w = cb;
		full_row = true;
		break;
	}
	case OBS_PROPERTY_INT: {
		auto *sb = new QSpinBox();
		sb->setRange(obs_property_int_min(prop), obs_property_int_max(prop));
		sb->setSingleStep(obs_property_int_step(prop));
		const char *suffix = obs_property_int_suffix(prop);
		if (suffix)
			sb->setSuffix(QString::fromUtf8(suffix));
		sb->setValue((int)obs_data_get_int(settings, name));
		QObject::connect(sb, &QSpinBox::valueChanged, this, [this, prop, name](int v) {
			obs_data_set_int(settings, name, v);
			Changed(prop);
		});
		w = sb;
		break;
	}
	case OBS_PROPERTY_FLOAT: {
		auto *sb = new QDoubleSpinBox();
		sb->setRange(obs_property_float_min(prop), obs_property_float_max(prop));
		sb->setSingleStep(obs_property_float_step(prop));
		sb->setDecimals(3);
		const char *suffix = obs_property_float_suffix(prop);
		if (suffix)
			sb->setSuffix(QString::fromUtf8(suffix));
		sb->setValue(obs_data_get_double(settings, name));
		QObject::connect(sb, &QDoubleSpinBox::valueChanged, this, [this, prop, name](double v) {
			obs_data_set_double(settings, name, v);
			Changed(prop);
		});
		w = sb;
		break;
	}
	case OBS_PROPERTY_TEXT: {
		if (obs_property_text_type(prop) == OBS_TEXT_INFO) {
			auto *l = new QLabel(QString::fromUtf8(desc ? desc : ""));
			l->setWordWrap(true);
			w = l;
			full_row = true;
			break;
		}
		auto *le = new QLineEdit(QString::fromUtf8(obs_data_get_string(settings, name)));
		if (obs_property_text_type(prop) == OBS_TEXT_PASSWORD)
			le->setEchoMode(QLineEdit::Password);
		QObject::connect(le, &QLineEdit::editingFinished, this, [this, prop, name, le] {
			obs_data_set_string(settings, name, le->text().toUtf8().constData());
			Changed(prop);
		});
		w = le;
		break;
	}
	case OBS_PROPERTY_LIST: {
		auto *combo = new QComboBox();
		const size_t n = obs_property_list_item_count(prop);
		for (size_t i = 0; i < n; i++) {
			combo->addItem(QString::fromUtf8(obs_property_list_item_name(prop, i)));
			const char *sv = obs_property_list_format(prop) == OBS_COMBO_FORMAT_STRING
						 ? obs_property_list_item_string(prop, i)
						 : nullptr;
			auto dv = disabled_values.find(name ? name : "");
			const bool blocked = sv && dv != disabled_values.end() && dv->second.count(sv);
			if (obs_property_list_item_disabled(prop, i) || blocked) {
				auto *model = combo->model();
				model->setData(model->index((int)i, 0), 0, Qt::UserRole - 1);
			}
		}
		select_list_item(combo, prop, settings, name);
		QObject::connect(combo, &QComboBox::currentIndexChanged, this, [this, prop, name](int idx) {
			if (idx < 0)
				return;
			switch (obs_property_list_format(prop)) {
			case OBS_COMBO_FORMAT_INT:
				obs_data_set_int(settings, name, obs_property_list_item_int(prop, idx));
				break;
			case OBS_COMBO_FORMAT_FLOAT:
				obs_data_set_double(settings, name, obs_property_list_item_float(prop, idx));
				break;
			case OBS_COMBO_FORMAT_STRING:
				obs_data_set_string(settings, name, obs_property_list_item_string(prop, idx));
				break;
			case OBS_COMBO_FORMAT_BOOL:
				obs_data_set_bool(settings, name, obs_property_list_item_bool(prop, idx));
				break;
			default:
				break;
			}
			Changed(prop);
		});
		w = combo;
		break;
	}
	case OBS_PROPERTY_GROUP: {
		auto *box = new QGroupBox(QString::fromUtf8(desc ? desc : ""));
		if (obs_property_group_type(prop) == OBS_GROUP_CHECKABLE) {
			box->setCheckable(true);
			box->setChecked(obs_data_get_bool(settings, name));
			QObject::connect(box, &QGroupBox::toggled, this, [this, prop, name](bool on) {
				obs_data_set_bool(settings, name, on);
				Changed(prop);
			});
		}
		auto *inner = new QFormLayout(box);
		AddProperties(obs_property_group_content(prop), inner);
		w = box;
		full_row = true;
		break;
	}
	default:
		/* paths, colors, fonts, buttons... not used by encoders */
		return;
	}

	w->setEnabled(enabled);
	if (tip && *tip)
		w->setToolTip(QString::fromUtf8(tip));
	if (full_row)
		form->addRow(w);
	else
		form->addRow(QString::fromUtf8(desc ? desc : name), w);
}
