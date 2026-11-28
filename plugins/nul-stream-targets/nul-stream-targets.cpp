/*
    Nuldrums / NulStream: stream targets plugin.
    SPDX-License-Identifier: GPL-2.0-or-later

    A dock that stores a named list of Twitch stream keys and lets you switch
    which account you're broadcasting to with one click -- without touching the
    encoder, scenes, hotkeys, etc. This is the lightweight alternative to
    keeping a whole OBS profile per account.

    Switching a target changes the *destination*: the plugin reads the active
    streaming service, swaps its "key" (forcing service=Twitch, server=auto if
    the current service isn't Twitch), and re-applies it via the frontend API --
    exactly the same create/set/save dance OBSBasic::LoadService/SetService/
    SaveService do.

    It also applies a per-account output (scaled) resolution policy (see
    kResRules): the main affiliate account streams "2K" 1440p while the
    non-affiliate off-hours account drops to 1080p so it's watchable on mobile.
    The base canvas is left untouched; only the scaled output is rescaled, via
    the same persist-to-profile + obs_reset_video path the Settings dialog uses.

    Targets live in plugin_config/nul-stream-targets/targets.json (global, i.e.
    shared across every profile). Switching is refused while a stream is live.

    The file also records which target is currently active as top-level
    "activeUserId"/"activeName" (the user id is parsed from the Twitch stream
    key, which is live_<userId>_<secret>). nul-chat-hub watches this file so the
    chat hub / avatars / StreamToons follow whichever account you're about to
    broadcast to -- see nul-chat-hub/src/target.ts.
*/

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <obs.h>
#include <util/platform.h>
#include <util/config-file.h>

#include <cstring>

#include <QWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPushButton>
#include <QLabel>
#include <QDialog>
#include <QFormLayout>
#include <QLineEdit>
#include <QDialogButtonBox>
#include <QMessageBox>
#include <QFont>
#include <QString>
#include <QStringList>
#include <QVector>

OBS_DECLARE_MODULE()

namespace {

#define SLOG(level, fmt, ...) blog(level, "[nul-targets] " fmt, ##__VA_ARGS__)

struct Target {
	QString name;
	QString key;
};

/* Per-account output (scaled) resolution policy.
 *
 * The main affiliate account (trikeri_omni) streams full "2K" 1440p; Twitch
 * transcodes it so mobile viewers get lower rungs. The off-hours account
 * (troy_work) isn't affiliate yet, so Twitch offers viewers only the source
 * rung -- 1440p there is brutal on phones -- so we send a friendlier 1080p.
 *
 * Keyed on the stable Twitch broadcaster id (parsed from the stream key), so
 * rotating a key's secret doesn't break the mapping. Anything not listed here
 * (i.e. the main account and any future channel) defaults to 1440p. Edit the
 * table below to change the policy or add channels. */
constexpr int kMainOutputCX = 2560, kMainOutputCY = 1440; /* 2K, default */
constexpr int kOffOutputCX = 1920, kOffOutputCY = 1080;   /* mobile-friendly */

struct ResRule {
	const char *userId;
	int cx;
	int cy;
};
constexpr ResRule kResRules[] = {
	{"1518269564", kOffOutputCX, kOffOutputCY}, /* troy_work (off hours) -> 1080p */
};

/* Twitch stream keys are "live_<userId>_<secret>" -- pull out the broadcaster
 * id so the hub can route to the right channel without needing the secret. */
QString userIdFromKey(const QString &key)
{
	const QStringList parts = key.split('_');
	if (parts.size() >= 3 && parts[0] == QStringLiteral("live") && !parts[1].isEmpty())
		return parts[1];
	return QString();
}

/* Read the "key" of the currently-active streaming service (may be empty). */
QString currentServiceKey()
{
	obs_service_t *cur = obs_frontend_get_streaming_service(); /* borrowed */
	if (!cur)
		return QString();
	obs_data_t *settings = obs_service_get_settings(cur);
	QString key = QString::fromUtf8(obs_data_get_string(settings, "key"));
	obs_data_release(settings);
	return key;
}

/* Swap the active streaming service to `key` (Twitch). Returns false (and warns)
 * if a stream is live. Mirrors OBSBasic's create -> set -> release -> save. */
bool applyKey(const QString &key)
{
	if (obs_frontend_streaming_active()) {
		SLOG(LOG_WARNING, "refusing to switch target while streaming is active");
		return false;
	}

	obs_service_t *cur = obs_frontend_get_streaming_service(); /* borrowed */
	obs_data_t *settings = cur ? obs_service_get_settings(cur) : obs_data_create();

	/* Twitch-only: if the current service isn't Twitch, coerce it to a sane
	 * Twitch default. Otherwise keep whatever server the user had. */
	const char *svc = obs_data_get_string(settings, "service");
	if (!svc || std::strcmp(svc, "Twitch") != 0) {
		obs_data_set_string(settings, "service", "Twitch");
		obs_data_set_string(settings, "server", "auto");
	}
	obs_data_set_string(settings, "key", key.toUtf8().constData());

	obs_service_t *newSvc = obs_service_create("rtmp_common", "default_service", settings, nullptr);
	obs_data_release(settings);
	if (!newSvc) {
		SLOG(LOG_WARNING, "failed to create service");
		return false;
	}

	obs_frontend_set_streaming_service(newSvc); /* OBSBasic::service adopts (adds ref) */
	obs_service_release(newSvc);                /* drop our creation ref */
	obs_frontend_save_streaming_service();
	SLOG(LOG_INFO, "switched streaming target");
	return true;
}

/* Look up the output (scaled) resolution for a target by its broadcaster id.
 * Falls through to the 1440p default for the main account / anything unlisted. */
void resolutionForKey(const QString &key, int &cx, int &cy)
{
	const QString uid = userIdFromKey(key);
	for (const ResRule &r : kResRules) {
		if (uid == QString::fromUtf8(r.userId)) {
			cx = r.cx;
			cy = r.cy;
			return;
		}
	}
	cx = kMainOutputCX;
	cy = kMainOutputCY;
}

/* Set the output (scaled) resolution: persist it into the active profile (so
 * Settings and the next launch agree) and apply it live via obs_reset_video.
 * Only ever called while offline (switching is refused mid-stream); if a
 * recording/virtualcam is still active obs_reset_video will refuse, which we
 * treat as non-fatal -- the persisted value takes effect on the next reset. */
void applyOutputResolution(int cx, int cy)
{
	config_t *cfg = obs_frontend_get_profile_config();
	if (cfg) {
		config_set_uint(cfg, "Video", "OutputCX", (uint32_t)cx);
		config_set_uint(cfg, "Video", "OutputCY", (uint32_t)cy);
		config_save_safe(cfg, "tmp", nullptr);
	}

	struct obs_video_info ovi;
	if (!obs_get_video_info(&ovi)) {
		SLOG(LOG_WARNING, "no active video; %dx%d applies on next launch", cx, cy);
		return;
	}
	if ((int)ovi.output_width == cx && (int)ovi.output_height == cy)
		return; /* already there */

	ovi.output_width = (uint32_t)cx;
	ovi.output_height = (uint32_t)cy;
	const int ret = obs_reset_video(&ovi);
	if (ret != OBS_VIDEO_SUCCESS)
		SLOG(LOG_WARNING, "obs_reset_video failed (%d); %dx%d applies on next reset",
		     ret, cx, cy);
	else
		SLOG(LOG_INFO, "output (scaled) resolution set to %dx%d", cx, cy);
}

/* plugin_config/nul-stream-targets/targets.json, with its dir ensured. */
QString targetsFilePath()
{
	char *path = obs_module_config_path("targets.json");
	QString qpath = QString::fromUtf8(path ? path : "");
	if (path) {
		/* Ensure the parent directory exists (os_mkdirs is idempotent). */
		char *dir = obs_module_config_path(nullptr);
		if (dir) {
			os_mkdirs(dir);
			bfree(dir);
		}
		bfree(path);
	}
	return qpath;
}

class StreamTargetsDock : public QWidget {
public:
	explicit StreamTargetsDock(QWidget *parent = nullptr) : QWidget(parent)
	{
		auto *outer = new QVBoxLayout(this);
		outer->setContentsMargins(6, 6, 6, 6);

		m_list = new QListWidget(this);
		outer->addWidget(m_list, 1);

		auto *row = new QHBoxLayout();
		auto *switchBtn = new QPushButton(QStringLiteral("Switch"), this);
		auto *addBtn = new QPushButton(QStringLiteral("Add"), this);
		auto *editBtn = new QPushButton(QStringLiteral("Edit"), this);
		auto *rmBtn = new QPushButton(QStringLiteral("Remove"), this);
		row->addWidget(switchBtn);
		row->addWidget(addBtn);
		row->addWidget(editBtn);
		row->addWidget(rmBtn);
		outer->addLayout(row);

		m_status = new QLabel(this);
		m_status->setWordWrap(true);
		QFont f = m_status->font();
		f.setPointSizeF(f.pointSizeF() * 0.9);
		m_status->setFont(f);
		outer->addWidget(m_status);

		connect(switchBtn, &QPushButton::clicked, this, [this] { applySelected(); });
		connect(m_list, &QListWidget::itemDoubleClicked, this,
			[this](QListWidgetItem *) { applySelected(); });
		connect(addBtn, &QPushButton::clicked, this, [this] { addTarget(); });
		connect(editBtn, &QPushButton::clicked, this, [this] { editSelected(); });
		connect(rmBtn, &QPushButton::clicked, this, [this] { removeSelected(); });

		load();
		refresh();
	}

private:
	void load()
	{
		m_targets.clear();
		const QString path = targetsFilePath();
		obs_data_t *data = obs_data_create_from_json_file(path.toUtf8().constData());
		if (!data)
			return;
		obs_data_array_t *arr = obs_data_get_array(data, "targets");
		const size_t count = arr ? obs_data_array_count(arr) : 0;
		for (size_t i = 0; i < count; i++) {
			obs_data_t *item = obs_data_array_item(arr, i);
			Target t;
			t.name = QString::fromUtf8(obs_data_get_string(item, "name"));
			t.key = QString::fromUtf8(obs_data_get_string(item, "key"));
			obs_data_release(item);
			if (!t.name.isEmpty())
				m_targets.push_back(t);
		}
		if (arr)
			obs_data_array_release(arr);
		obs_data_release(data);
	}

	void save()
	{
		obs_data_t *data = obs_data_create();
		obs_data_array_t *arr = obs_data_array_create();
		for (const Target &t : m_targets) {
			obs_data_t *item = obs_data_create();
			obs_data_set_string(item, "name", t.name.toUtf8().constData());
			obs_data_set_string(item, "key", t.key.toUtf8().constData());
			obs_data_array_push_back(arr, item);
			obs_data_release(item);
		}
		obs_data_set_array(data, "targets", arr);
		/* Which target is live now, for nul-chat-hub to follow. */
		obs_data_set_string(data, "activeUserId", m_activeUserId.toUtf8().constData());
		obs_data_set_string(data, "activeName", m_activeName.toUtf8().constData());
		const QString path = targetsFilePath();
		if (!obs_data_save_json_safe(data, path.toUtf8().constData(), "tmp", "bak"))
			SLOG(LOG_WARNING, "failed to save targets.json");
		obs_data_array_release(arr);
		obs_data_release(data);
	}

	/* Re-save (updating the active marker) only if the active target changed. */
	void persistActiveIfChanged()
	{
		if (m_activeUserId == m_persistedActiveUserId)
			return;
		m_persistedActiveUserId = m_activeUserId;
		save();
	}

	void refresh()
	{
		const int prevRow = m_list->currentRow();
		m_list->clear();
		const QString activeKey = currentServiceKey();
		m_activeUserId.clear();
		m_activeName.clear();
		for (const Target &t : m_targets) {
			const bool active = !t.key.isEmpty() && t.key == activeKey;
			QString label = t.name;
			if (active) {
				label += QStringLiteral("   ● live");
				m_activeName = t.name;
				m_activeUserId = userIdFromKey(t.key);
			}
			auto *item = new QListWidgetItem(label, m_list);
			if (active) {
				QFont f = item->font();
				f.setBold(true);
				item->setFont(f);
			}
		}
		if (prevRow >= 0 && prevRow < m_list->count())
			m_list->setCurrentRow(prevRow);

		/* Persist the active marker so nul-chat-hub can pick it up (only when it
		 * actually changed, to avoid needless writes / watch churn). */
		persistActiveIfChanged();

		const int n = m_targets.size();
		m_status->setText(n == 0
					  ? QStringLiteral("No targets yet. Click Add to save a stream key.")
					  : QStringLiteral("%1 target%2 saved. Double-click to switch.")
						    .arg(n)
						    .arg(n == 1 ? QString() : QStringLiteral("s")));
	}

	int selectedIndex() const { return m_list->currentRow(); }

	/* Modal name+key editor. Returns true if accepted; fills `out`. */
	bool editDialog(const QString &title, const Target &in, Target &out)
	{
		QDialog dlg(this);
		dlg.setWindowTitle(title);
		auto *form = new QFormLayout(&dlg);

		auto *nameEdit = new QLineEdit(in.name, &dlg);
		nameEdit->setPlaceholderText(QStringLiteral("e.g. Main account"));

		auto *keyEdit = new QLineEdit(in.key, &dlg);
		keyEdit->setEchoMode(QLineEdit::Password);
		keyEdit->setPlaceholderText(QStringLiteral("live_..."));

		auto *reveal = new QPushButton(QStringLiteral("Show"), &dlg);
		reveal->setCheckable(true);
		connect(reveal, &QPushButton::toggled, keyEdit, [keyEdit](bool on) {
			keyEdit->setEchoMode(on ? QLineEdit::Normal : QLineEdit::Password);
		});
		auto *keyRow = new QHBoxLayout();
		keyRow->addWidget(keyEdit, 1);
		keyRow->addWidget(reveal);

		form->addRow(QStringLiteral("Name"), nameEdit);
		form->addRow(QStringLiteral("Stream key"), keyRow);

		auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
		form->addRow(buttons);
		connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
		connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

		if (dlg.exec() != QDialog::Accepted)
			return false;

		out.name = nameEdit->text().trimmed();
		out.key = keyEdit->text().trimmed();
		if (out.name.isEmpty()) {
			QMessageBox::warning(this, QStringLiteral("Stream Targets"),
					     QStringLiteral("Name can't be empty."));
			return false;
		}
		if (out.key.isEmpty()) {
			QMessageBox::warning(this, QStringLiteral("Stream Targets"),
					     QStringLiteral("Stream key can't be empty."));
			return false;
		}
		return true;
	}

	void addTarget()
	{
		Target in;
		in.key = currentServiceKey(); /* prefill from whatever's set now */
		Target out;
		if (!editDialog(QStringLiteral("Add stream target"), in, out))
			return;
		m_targets.push_back(out);
		save();
		refresh();
		m_list->setCurrentRow(m_targets.size() - 1);
	}

	void editSelected()
	{
		const int idx = selectedIndex();
		if (idx < 0 || idx >= m_targets.size())
			return;
		Target out;
		if (!editDialog(QStringLiteral("Edit stream target"), m_targets[idx], out))
			return;
		m_targets[idx] = out;
		save();
		refresh();
		m_list->setCurrentRow(idx);
	}

	void removeSelected()
	{
		const int idx = selectedIndex();
		if (idx < 0 || idx >= m_targets.size())
			return;
		const QString name = m_targets[idx].name;
		if (QMessageBox::question(this, QStringLiteral("Stream Targets"),
					  QStringLiteral("Remove target \"%1\"?").arg(name)) !=
		    QMessageBox::Yes)
			return;
		m_targets.remove(idx);
		save();
		refresh();
	}

	void applySelected()
	{
		const int idx = selectedIndex();
		if (idx < 0 || idx >= m_targets.size())
			return;
		const Target t = m_targets[idx];
		if (obs_frontend_streaming_active()) {
			QMessageBox::warning(
				this, QStringLiteral("Stream Targets"),
				QStringLiteral("You're live right now. Stop the stream before "
					       "switching accounts."));
			return;
		}
		if (applyKey(t.key)) {
			int cx = kMainOutputCX, cy = kMainOutputCY;
			resolutionForKey(t.key, cx, cy);
			applyOutputResolution(cx, cy);
			m_status->setText(QStringLiteral("Now streaming to: %1  (%2×%3)")
						  .arg(t.name)
						  .arg(cx)
						  .arg(cy));
			refresh();
		}
	}

	QListWidget *m_list = nullptr;
	QLabel *m_status = nullptr;
	QVector<Target> m_targets;
	QString m_activeUserId;       // broadcaster id of the active target (from its key)
	QString m_activeName;         // friendly name of the active target
	QString m_persistedActiveUserId; // last value written, to skip no-op saves
};

StreamTargetsDock *g_dock = nullptr;

void onFrontendEvent(enum obs_frontend_event event, void *)
{
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
		if (!g_dock) {
			g_dock = new StreamTargetsDock();
			/* Dock takes ownership of the widget (reparents it). */
			obs_frontend_add_dock_by_id("nul_stream_targets", "Stream Targets", g_dock);
			SLOG(LOG_INFO, "dock registered");
		}
	}
}

} // namespace

bool obs_module_load(void)
{
	obs_frontend_add_event_callback(onFrontendEvent, nullptr);
	SLOG(LOG_INFO, "NulStream stream targets loaded");
	return true;
}

void obs_module_unload(void)
{
	/* The dock widget is owned by the main window's dock and destroyed with
	 * it; don't delete it here. */
	g_dock = nullptr;
}
