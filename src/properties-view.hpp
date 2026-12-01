#pragma once

#include <obs.h>

#include <QWidget>

#include <functional>
#include <map>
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
	/* hidden: property names not shown; disabled_values: list values that
	 * cannot be chosen (shown greyed out), per property name. */
	EncoderPropertiesView(const char *encoder_id, obs_data_t *settings, std::set<std::string> hidden,
			      std::function<void()> on_changed, QWidget *parent = nullptr,
			      std::map<std::string, std::set<std::string>> disabled_values = {});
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
	std::map<std::string, std::set<std::string>> disabled_values;
	std::function<void()> on_changed;
	QVBoxLayout *outer = nullptr;
	QWidget *content = nullptr;
	bool rebuild_pending = false;
};
