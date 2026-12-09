#include "notices.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>

#include <QMessageBox>
#include <QPointer>
#include <QWidget>

#include <algorithm>
#include <mutex>
#include <vector>

namespace {
std::mutex notices_mutex;
std::vector<std::string> pending[2];
std::vector<QPointer<QMessageBox>> open_boxes;

size_t index_of(SyncTarget target)
{
	return target == SyncTarget::Streaming ? 1 : 0;
}
} // namespace

void NoteFailure(SyncTarget target, const std::string &label, const char *reason, const char *detail)
{
	std::string line = label.empty() ? std::string(reason ? reason : "") : label + ": " + (reason ? reason : "");
	if (detail && *detail)
		line += std::string(" (") + detail + ")";
	std::lock_guard<std::mutex> lock(notices_mutex);
	auto &v = pending[index_of(target)];
	if (v.size() < 20 && std::find(v.begin(), v.end(), line) == v.end())
		v.push_back(line);
}

void ShowPendingNotices(SyncTarget target)
{
	std::vector<std::string> lines;
	{
		std::lock_guard<std::mutex> lock(notices_mutex);
		lines.swap(pending[index_of(target)]);
	}
	if (lines.empty())
		return;
	obs_log(LOG_WARNING, "[notice] %zu problem(s) with extra outputs:", lines.size());
	for (auto &l : lines)
		obs_log(LOG_WARNING, "[notice]   %s", l.c_str());

	QString text = QString::fromUtf8(obs_module_text(target == SyncTarget::Streaming ? "Notice.HeaderStreaming"
												 : "Notice.HeaderRecording"));
	text += "\n";
	for (auto &l : lines)
		text += QStringLiteral("\n") + QChar(0x2022) + QChar(' ') + QString::fromUtf8(l.c_str());
	text += "\n\n" + QString::fromUtf8(obs_module_text("Notice.SeeLog"));

	auto *parent = static_cast<QWidget *>(obs_frontend_get_main_window());
	auto *box = new QMessageBox(QMessageBox::Warning, QString::fromUtf8(obs_module_text("Notice.Title")), text,
				    QMessageBox::Ok, parent);
	box->setAttribute(Qt::WA_DeleteOnClose);
	box->setWindowModality(Qt::NonModal);
	box->show();

	open_boxes.erase(std::remove_if(open_boxes.begin(), open_boxes.end(), [](auto &p) { return p.isNull(); }),
			 open_boxes.end());
	open_boxes.emplace_back(box);
}

void ClearNotices()
{
	{
		std::lock_guard<std::mutex> lock(notices_mutex);
		pending[0].clear();
		pending[1].clear();
	}
	for (auto &p : open_boxes)
		delete p.data();
	open_boxes.clear();
}
