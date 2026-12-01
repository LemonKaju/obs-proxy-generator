#pragma once

#include <obs.h>

#include <QWidget>

#include <functional>
#include <set>
#include <string>

class QFormLayout;
class QVBoxLayout;

/*
 * Minimal generic editor for an encoder's obs_properties_t (OBS's own
 * OBSPropertiesView is not part of the frontend API). Edits go straight into
 * `settings`; `on_changed` fires after every edit.
 */
class EncoderPropertiesView : public QWidget {
public:
	EncoderPropertiesView(const char *encoder_id, obs_data_t *settings, std::set<std::string> hidden,
			      std::function<void()> on_changed, QWidget *parent = nullptr);
	~EncoderPropertiesView() override;

private:
	void Rebuild();
	void ScheduleRebuild();
	void AddProperties(obs_properties_t *props, QFormLayout *form);
	void AddProperty(obs_property_t *prop, QFormLayout *form);
	void Changed(obs_property_t *prop);

	std::string id;
	obs_data_t *settings;
	obs_properties_t *props = nullptr;
	std::set<std::string> hidden;
	std::function<void()> on_changed;
	QVBoxLayout *outer = nullptr;
	QWidget *content = nullptr;
	bool rebuild_pending = false;
};
