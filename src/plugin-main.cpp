#include <obs-data.h>
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <QMainWindow>
#include <QDesktopServices>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <memory>
#include "ui/menu_manager.hpp"
#include "ui/dialog_factory.hpp"
#include "core/config_manager.hpp"
#include "core/qr_generator.hpp"
#include "core/obs_stream_target.hpp"
#include "bilibili_api.hpp"
#include "http_client.hpp"
#include "plugin_utils.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

// Result of a background request. The worker thread only writes it, the
// continuation (which runs on the UI thread) only reads it, so no plugin state
// is touched from the worker.
struct LoginResult {
	bool loggedIn = false;
	bool roomOk = false;
	std::string message;
	std::string mid;
	std::string roomId;
	std::string csrfToken;
	std::string cookies;
	Bili::RoomInfo roomInfo;
};

struct QrCodeResult {
	bool ok = false;
	std::string qrData;
	std::string qrKey;
	std::string deviceCookies;
	std::string message;
};

struct StreamResult {
	bool ok = false;
	int errorCode = 0;
	std::string message;
	std::string rtmpAddr;
	std::string rtmpCode;
	std::string faceUrl;
	std::string cookies;
};

struct UpdateResult {
	bool ok = false;
	std::string message;
	std::string cookies;
};

struct RoomSettingsResult {
	Bili::RoomInfo roomInfo;
	json11::Json partitions;
	std::string infoMessage;
	std::string partitionMessage;
	std::string cookies;
};

// Copies the fields the settings dialog shows. Returns true when persisted
// values changed, so the caller knows whether a save is needed.
static bool applyRoomInfo(Bili::Config &config, const Bili::RoomInfo &info)
{
	if (!info.valid)
		return false;
	bool changed = false;
	if (config.title != info.title) {
		config.title = info.title;
		changed = true;
	}
	if (config.area_id != info.area_id) {
		config.area_id = info.area_id;
		changed = true;
	}
	if (config.part_id != info.part_id) {
		config.part_id = info.part_id;
		changed = true;
	}
	return changed;
}

class BilibiliStreamPlugin : public QObject {
	Q_OBJECT
public:
	explicit BilibiliStreamPlugin(QMainWindow *parent);
	~BilibiliStreamPlugin();

private slots:
	void onScanQrcode();
	void onLogout();
	void onStreamToggle();
	void onOpenRoom();
	void onUpdateRoomInfo();

private:
	static void onFrontendEvent(enum obs_frontend_event event, void *data);
	void updateActions();
	bool roomReady() const;
	void openLiveRoom();
	void setBusy(bool busy);
	void refreshLoginState(const std::string &cookies, bool interactive = false);
	void keepCookies(const std::string &cookies);
	void startLive(bool afterFaceAuth);
	void stopLive(bool quiet);
	void offerToStopRoom();
	void showStreamStarted(const std::string &rtmpAddr, const std::string &rtmpCode);
	void applyRoomTitle(const std::string &title);
	void applyRoomPartition(int areaId, int partId);

	Core::ConfigManager m_config;
	UI::MenuManager *m_menu;
	bool m_busy = false;
	bool m_checkingLogin = false;
	bool m_exiting = false;
};

BilibiliStreamPlugin::BilibiliStreamPlugin(QMainWindow *parent)
	: QObject(nullptr),
	  m_menu(new UI::MenuManager(parent->menuBar(), this))
{
	m_config.load();

	connect(m_menu, &UI::MenuManager::scanQrcodeClicked, this, &BilibiliStreamPlugin::onScanQrcode);
	connect(m_menu, &UI::MenuManager::logoutClicked, this, &BilibiliStreamPlugin::onLogout);
	connect(m_menu, &UI::MenuManager::streamToggleClicked, this, &BilibiliStreamPlugin::onStreamToggle);
	connect(m_menu, &UI::MenuManager::openRoomClicked, this, &BilibiliStreamPlugin::onOpenRoom);
	connect(m_menu, &UI::MenuManager::updateRoomInfoClicked, this, &BilibiliStreamPlugin::onUpdateRoomInfo);
	obs_frontend_add_event_callback(onFrontendEvent, this);

	const auto &cfg = m_config.config();
	if (!cfg.cookies.empty())
		refreshLoginState(cfg.cookies);
	else
		updateActions();
}

BilibiliStreamPlugin::~BilibiliStreamPlugin()
{
	obs_frontend_remove_event_callback(onFrontendEvent, this);
	obs_log(LOG_DEBUG, "释放 BilibiliStreamPlugin 资源");
}

void BilibiliStreamPlugin::onFrontendEvent(enum obs_frontend_event event, void *data)
{
	auto *self = static_cast<BilibiliStreamPlugin *>(data);
	switch (event) {
	case OBS_FRONTEND_EVENT_EXIT:
	case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
		self->m_exiting = true;
		break;
	case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
		// Leave the frontend callback before showing a dialog.
		QTimer::singleShot(0, self, [self]() { self->offerToStopRoom(); });
		break;
	default:
		break;
	}
}

bool BilibiliStreamPlugin::roomReady() const
{
	const auto &cfg = m_config.config();
	return cfg.login_status && !cfg.room_id.empty() && !cfg.csrf_token.empty();
}

void BilibiliStreamPlugin::updateActions()
{
	const auto &cfg = m_config.config();
	auto &actions = m_menu->actions();
	const bool ready = roomReady();
	QString status = QStringLiteral("未登录，请扫码登录");
	if (m_checkingLogin)
		status = QStringLiteral("正在检查登录状态…");
	else if (cfg.login_status)
		status = ready ? (cfg.streaming ? QStringLiteral("已登录 · 直播中") : QStringLiteral("已登录"))
			       : QStringLiteral("已登录，直播间未就绪");
	else if (!cfg.cookies.empty())
		status = QStringLiteral("无法确认登录状态，请重新扫码");
	actions.loginStatus->setText(status);
	actions.scanQrcode->setEnabled(!m_busy);
	actions.logout->setEnabled(!m_busy && !cfg.cookies.empty());
	actions.streamToggle->setText(cfg.streaming ? QStringLiteral("关闭直播间") : QStringLiteral("开始直播"));
	actions.streamToggle->setEnabled(!m_busy && ready);
	actions.openRoom->setEnabled(!m_busy && ready);
	actions.updateRoomInfo->setEnabled(!m_busy && ready);
}

void BilibiliStreamPlugin::setBusy(bool busy)
{
	m_busy = busy;
	updateActions();
}

// Bilibili refreshes cookies on its answers; keep them the way a browser would,
// so the session and the device identity do not drift from what it handed out.
void BilibiliStreamPlugin::keepCookies(const std::string &cookies)
{
	auto &cfg = m_config.config();
	if (cookies.empty() || cfg.cookies.empty() || cookies == cfg.cookies ||
	    Bili::cookieValue(cookies, "DedeUserID") != Bili::cookieValue(cfg.cookies, "DedeUserID") ||
	    Bili::cookieValue(cookies, "SESSDATA").empty())
		return;
	cfg.cookies = cookies;
	m_config.save();
}

void BilibiliStreamPlugin::refreshLoginState(const std::string &cookies, bool interactive)
{
	if (m_busy)
		return;

	auto result = std::make_shared<LoginResult>();
	m_checkingLogin = true;
	setBusy(true);
	Http::HttpClient::runAsync(
		this,
		[cookies, result]() {
			result->cookies = cookies;
			Bili::BiliApi::ensureDeviceId(result->cookies);
			result->loggedIn =
				Bili::BiliApi::checkLoginStatus(result->cookies, result->message, result->mid);
			if (result->loggedIn)
				result->roomOk = Bili::BiliApi::getRoomIdAndCsrf(result->cookies, result->roomId,
										 result->csrfToken, result->roomInfo,
										 result->message);
		},
		[this, interactive, result]() {
			auto &cfg = m_config.config();
			bool save = false;
			if (result->loggedIn) {
				if (cfg.mid != result->mid)
					cfg.streaming = false;
				if (cfg.cookies != result->cookies) {
					cfg.cookies = result->cookies;
					save = true;
				}
			}
			if (!interactive || result->loggedIn) {
				cfg.login_status = result->loggedIn;
				cfg.mid = result->mid;
				cfg.room_id = result->roomOk ? result->roomId : std::string{};
				cfg.csrf_token = result->roomOk ? result->csrfToken : std::string{};
				// The room may have been started before OBS was restarted or
				// from another device; follow what Bilibili reports.
				if (result->roomOk && result->roomInfo.valid) {
					cfg.streaming = result->roomInfo.live;
					if (applyRoomInfo(cfg, result->roomInfo))
						save = true;
				}
			}
			if (save)
				m_config.save();
			m_checkingLogin = false;
			setBusy(false);
			if (interactive && !result->roomOk) {
				const auto message = result->message.empty()
							     ? QStringLiteral("无法确认登录状态，请重新扫码")
							     : QString::fromUtf8(result->message);
				UI::DialogFactory::message(message, "登录");
			}
		});
}

void BilibiliStreamPlugin::applyRoomTitle(const std::string &title)
{
	if (m_busy)
		return;

	auto config = m_config.config();
	auto result = std::make_shared<UpdateResult>();
	setBusy(true);
	Http::HttpClient::runAsync(
		this,
		[config, title, result]() mutable {
			result->ok = Bili::BiliApi::updateRoomInfo(config, result->message, title, -1);
			result->cookies = config.cookies;
		},
		[this, title, result]() {
			setBusy(false);
			keepCookies(result->cookies);
			if (result->ok) {
				m_config.config().title = title;
				m_config.save();
				UI::DialogFactory::message(QString::fromUtf8("直播间标题已更新"), "消息");
			} else {
				UI::DialogFactory::message(QString::fromUtf8(result->message), "错误");
			}
		});
}

void BilibiliStreamPlugin::applyRoomPartition(int areaId, int partId)
{
	if (m_busy)
		return;

	auto config = m_config.config();
	auto result = std::make_shared<UpdateResult>();
	setBusy(true);
	Http::HttpClient::runAsync(
		this,
		[config, areaId, result]() mutable {
			result->ok = Bili::BiliApi::updateRoomInfo(config, result->message, "", areaId);
			result->cookies = config.cookies;
		},
		[this, areaId, partId, result]() {
			setBusy(false);
			keepCookies(result->cookies);
			if (result->ok) {
				auto &cfg = m_config.config();
				cfg.part_id = partId;
				cfg.area_id = areaId;
				m_config.save();
				UI::DialogFactory::message(QString::fromUtf8("直播间分区已更新"), "消息");
			} else {
				UI::DialogFactory::message(QString::fromUtf8(result->message), "错误");
			}
		});
}

void BilibiliStreamPlugin::openLiveRoom()
{
	auto &cfg = m_config.config();
	if (cfg.room_id.empty()) {
		UI::DialogFactory::message(QString::fromUtf8("room_id 为空，请先登录或更新直播间信息"), "消息");
		return;
	}
	const QString url = QString("https://live.bilibili.com/%1").arg(QString::fromStdString(cfg.room_id));
	if (!QDesktopServices::openUrl(QUrl(url))) {
		UI::DialogFactory::message(QStringLiteral("无法打开浏览器，请手动访问：\n") + url, "消息");
	}
}

void BilibiliStreamPlugin::onOpenRoom()
{
	openLiveRoom();
}

void BilibiliStreamPlugin::onScanQrcode()
{
	if (m_busy)
		return;

	// Sign in on the device identity this installation already has, if any.
	std::string device;
	for (const char *name : {"buvid3", "buvid4", "b_nut"}) {
		const auto value = Bili::cookieValue(m_config.config().cookies, name);
		if (!value.empty())
			Bili::mergeCookies(device, std::string(name) + "=" + value);
	}

	auto result = std::make_shared<QrCodeResult>();
	setBusy(true);
	Http::HttpClient::runAsync(
		this,
		[device, result]() {
			result->deviceCookies = device;
			Bili::BiliApi::ensureDeviceId(result->deviceCookies);
			result->ok = Bili::BiliApi::getQrCode(result->deviceCookies, result->qrData, result->qrKey,
							      result->message);
		},
		[this, result]() {
			setBusy(false);
			if (!result->ok) {
				UI::DialogFactory::message(QString::fromUtf8(result->message), "消息");
				return;
			}

			auto parent = (QWidget *)obs_frontend_get_main_window();
			UI::DialogFactory::qrLogin(parent, result->qrData, result->qrKey, result->deviceCookies,
						   [this](const std::string &cookies) {
							   refreshLoginState(cookies, true);
						   });
		});
}

void BilibiliStreamPlugin::onLogout()
{
	if (m_busy || m_config.config().cookies.empty())
		return;

	const bool live = m_config.config().streaming;
	const QString text = live ? QStringLiteral("直播间仍在开播中，退出登录不会关闭直播间。确定要退出登录吗？")
				  : QStringLiteral("退出后需要重新扫码才能开播。确定要退出登录吗？");
	if (!UI::DialogFactory::confirm(nullptr, QStringLiteral("退出登录"), text, QStringLiteral("退出登录"),
					QStringLiteral("取消")))
		return;

	const std::string cookies = m_config.config().cookies;
	auto result = std::make_shared<UpdateResult>();
	setBusy(true);
	Http::HttpClient::runAsync(
		this, [cookies, result]() { result->ok = Bili::BiliApi::logout(cookies, result->message); },
		[this]() {
			// Forget the session locally even when Bilibili could not be reached.
			auto &cfg = m_config.config();
			cfg.cookies.clear();
			cfg.mid.clear();
			cfg.room_id.clear();
			cfg.csrf_token.clear();
			cfg.login_status = false;
			cfg.streaming = false;
			m_config.save();
			setBusy(false);
		});
}

void BilibiliStreamPlugin::onStreamToggle()
{
	if (m_busy)
		return;

	if (m_config.config().streaming)
		stopLive(false);
	else
		startLive(false);
}

void BilibiliStreamPlugin::stopLive(bool quiet)
{
	if (m_busy)
		return;

	auto config = m_config.config();
	auto result = std::make_shared<UpdateResult>();
	setBusy(true);
	Http::HttpClient::runAsync(
		this,
		[config, result]() mutable {
			result->ok = Bili::BiliApi::stopLive(config, result->message);
			result->cookies = config.cookies;
		},
		[this, quiet, result]() {
			setBusy(false);
			keepCookies(result->cookies);
			if (result->ok) {
				m_config.config().streaming = false;
				updateActions();
				if (!quiet)
					UI::DialogFactory::message(QString::fromUtf8("直播间已关闭"), "消息");
			} else {
				UI::DialogFactory::message(QString::fromUtf8(result->message), "消息");
			}
		});
}

void BilibiliStreamPlugin::startLive(bool afterFaceAuth)
{
	if (m_busy)
		return;

	if (!m_config.config().area_id) {
		UI::DialogFactory::message(QString::fromUtf8("请更新直播间分区"), "消息");
		return;
	}

	// startLive() performs blocking requests; run them on the worker thread and
	// apply the result (menu text, config) on the UI thread.
	auto config = m_config.config();
	auto result = std::make_shared<StreamResult>();
	setBusy(true);
	Http::HttpClient::runAsync(
		this,
		[config, result]() mutable {
			result->ok = Bili::BiliApi::startLive(config, result->rtmpAddr, result->rtmpCode,
							      result->message, result->errorCode, result->faceUrl);
			result->cookies = config.cookies;
		},
		[this, afterFaceAuth, result]() {
			setBusy(false);
			keepCookies(result->cookies);
			auto *parent = (QWidget *)obs_frontend_get_main_window();
			if (result->ok) {
				m_config.config().streaming = true;
				updateActions();
				showStreamStarted(result->rtmpAddr, result->rtmpCode);
			} else if (result->errorCode == Bili::FACE_AUTH_REQUIRED ||
				   result->errorCode == Bili::FACE_AUTH_REQUIRED_ALT) {
				if (UI::DialogFactory::faceAuth(parent, result->faceUrl,
								QString::fromUtf8(result->message), afterFaceAuth))
					startLive(true);
			} else {
				UI::DialogFactory::message(QString::fromUtf8(result->message.c_str()), "开播失败");
			}
		});
}

// The "OBS is already set up" reminder is shown once per stream. After that a
// go-live that finds OBS still set up for the same stream shows nothing. When
// OBS no longer matches, the full dialog comes back (and copies the server and
// key), and the reminder is shown once more after OBS matches again.
void BilibiliStreamPlugin::showStreamStarted(const std::string &rtmpAddr, const std::string &rtmpCode)
{
	auto &cfg = m_config.config();
	const std::string id = Core::ObsStreamTarget::streamId(rtmpCode);
	if (!id.empty() && cfg.ready_notice == id && Core::ObsStreamTarget::matches(rtmpAddr, rtmpCode))
		return;

	UI::DialogFactory::streamStarted((QWidget *)obs_frontend_get_main_window(), rtmpAddr, rtmpCode);

	// The user may have filled OBS in from the dialog; judge by the state after it.
	const std::string notice = Core::ObsStreamTarget::matches(rtmpAddr, rtmpCode) ? id : std::string{};
	if (cfg.ready_notice != notice) {
		cfg.ready_notice = notice;
		m_config.save();
	}
}

// OBS stopped streaming while the Bilibili room is still marked live: an open
// room with no stream shows viewers a dead broadcast, so offer to close it.
void BilibiliStreamPlugin::offerToStopRoom()
{
	if (m_exiting || m_busy || !roomReady() || !m_config.config().streaming || obs_frontend_streaming_active())
		return;

	if (UI::DialogFactory::confirm(nullptr, QStringLiteral("OBS 已停止推流"),
				       QStringLiteral("B 站直播间仍处于开播状态。要同时关闭直播间吗？"),
				       QStringLiteral("关闭直播间"), QStringLiteral("保持开播")))
		stopLive(true);
}

void BilibiliStreamPlugin::onUpdateRoomInfo()
{
	if (m_busy)
		return;

	auto parent = (QWidget *)obs_frontend_get_main_window();
	// The dialog shows the room's current title and partition, so fetch them
	// together with the partition list on the worker thread. Only then show the
	// dialog; a failed room-info request falls back to the last saved values.
	auto config = m_config.config();
	auto result = std::make_shared<RoomSettingsResult>();
	setBusy(true);
	Http::HttpClient::runAsync(
		this,
		[config, result]() mutable {
			Bili::BiliApi::getRoomInfo(config.cookies, config.room_id, result->roomInfo,
						   result->infoMessage);
			result->cookies = config.cookies;
			result->partitions = Bili::BiliApi::getPartitionList(result->partitionMessage);
		},
		[this, parent, result]() {
			setBusy(false);
			keepCookies(result->cookies);
			auto &cfg = m_config.config();
			if (applyRoomInfo(cfg, result->roomInfo))
				m_config.save();
			QStringList errors;
			if (!result->roomInfo.valid) {
				QString error = QString::fromUtf8(result->infoMessage.c_str());
				if (error.isEmpty())
					error = QStringLiteral("获取直播间信息失败");
				errors << error + QStringLiteral("。当前显示上次保存的信息。");
			}
			if (!result->partitionMessage.empty())
				errors << QString::fromUtf8(result->partitionMessage.c_str());
			UI::DialogFactory::roomSettings(
				parent, cfg.room_id, cfg.title, cfg.area_id, cfg.part_id, result->partitions,
				errors.join('\n'), [this](const std::string &title) { applyRoomTitle(title); },
				[this](int areaId, int partId) { applyRoomPartition(areaId, partId); });
		});
}

static BilibiliStreamPlugin *plugin = nullptr;

bool obs_module_load(void)
{
	obs_log(LOG_INFO, "插件版本: %s, commit: %s", PLUGIN_VERSION, PLUGIN_COMMIT);
	Bili::BiliApi::init();
	auto mainWindow = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	if (!mainWindow)
		return false;
	plugin = new BilibiliStreamPlugin(mainWindow);
	obs_log(LOG_INFO, "插件加载成功");
	return true;
}

void obs_module_unload(void)
{
	Bili::BiliApi::cleanup();
	delete plugin;
	plugin = nullptr;
	obs_log(LOG_INFO, "插件已卸载");
}

#include "plugin-main.moc"
