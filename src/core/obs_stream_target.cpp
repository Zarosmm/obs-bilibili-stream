#include "core/obs_stream_target.hpp"
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <QCryptographicHash>
#include <QString>
#include <QUrl>
#include <QUrlQuery>

namespace Core {

static QUrlQuery keyQuery(const std::string &key)
{
	QString text = QString::fromStdString(key);
	const int mark = text.indexOf(QLatin1Char('?'));
	return QUrlQuery(mark >= 0 ? text.mid(mark + 1) : text);
}

static bool isBilibiliIngest(const QUrl &url)
{
	const QString host = url.host().toLower();
	return host == QStringLiteral("bilivideo.com") || host.endsWith(QStringLiteral(".bilivideo.com"));
}

static QString normalizedPath(const QUrl &url)
{
	QString path = url.path();
	while (path.endsWith(QLatin1Char('/')))
		path.chop(1);
	return path;
}

bool ObsStreamTarget::sameStream(const std::string &serverA, const std::string &keyA, const std::string &serverB,
				 const std::string &keyB)
{
	if (serverA.empty() || keyA.empty() || serverB.empty() || keyB.empty())
		return false;

	const QUrl a(QString::fromStdString(serverA).trimmed());
	const QUrl b(QString::fromStdString(serverB).trimmed());
	if (!a.isValid() || !b.isValid() || a.scheme().compare(b.scheme(), Qt::CaseInsensitive) != 0)
		return false;
	// Bilibili hands out ingest hosts per start; any of its hosts with the same
	// application path accepts the stream.
	const bool sameServer = a.host().compare(b.host(), Qt::CaseInsensitive) == 0 ||
				(isBilibiliIngest(a) && isBilibiliIngest(b));
	if (!sameServer || normalizedPath(a) != normalizedPath(b))
		return false;

	const QUrlQuery qa = keyQuery(keyA);
	const QUrlQuery qb = keyQuery(keyB);
	const auto name = QStringLiteral("streamname");
	const auto secret = QStringLiteral("key");
	if (qa.hasQueryItem(name) && qa.hasQueryItem(secret) && qb.hasQueryItem(name) && qb.hasQueryItem(secret))
		return qa.queryItemValue(name) == qb.queryItemValue(name) &&
		       qa.queryItemValue(secret) == qb.queryItemValue(secret) && !qa.queryItemValue(secret).isEmpty();
	return keyA == keyB;
}

std::string ObsStreamTarget::streamId(const std::string &rtmpCode)
{
	if (rtmpCode.empty())
		return {};
	const QUrlQuery query = keyQuery(rtmpCode);
	const auto name = QStringLiteral("streamname");
	const auto secret = QStringLiteral("key");
	const QString identity = query.hasQueryItem(name) && query.hasQueryItem(secret)
					 ? query.queryItemValue(name) + QLatin1Char('\n') + query.queryItemValue(secret)
					 : QString::fromStdString(rtmpCode);
	return QCryptographicHash::hash(identity.toUtf8(), QCryptographicHash::Sha256).toHex().left(16).toStdString();
}

bool ObsStreamTarget::matches(const std::string &rtmpAddr, const std::string &rtmpCode)
{
	obs_service_t *service = obs_frontend_get_streaming_service();
	if (!service)
		return false;
	obs_data_t *settings = obs_service_get_settings(service);
	if (!settings)
		return false;
	const std::string server = obs_data_get_string(settings, "server");
	const std::string key = obs_data_get_string(settings, "key");
	obs_data_release(settings);
	return sameStream(server, key, rtmpAddr, rtmpCode);
}

std::string ObsStreamTarget::describeCurrent()
{
	obs_service_t *service = obs_frontend_get_streaming_service();
	if (!service)
		return "未设置";
	obs_data_t *settings = obs_service_get_settings(service);
	std::string description;
	const char *type = obs_service_get_type(service);
	if (settings) {
		const std::string name = obs_data_get_string(settings, "service");
		const std::string server = obs_data_get_string(settings, "server");
		if (type && std::string(type) == "rtmp_common" && !name.empty())
			description = name;
		else
			description = "自定义";
		if (!server.empty())
			description += "（" + server + "）";
		obs_data_release(settings);
	}
	return description.empty() ? "未设置" : description;
}

bool ObsStreamTarget::apply(const std::string &rtmpAddr, const std::string &rtmpCode)
{
	if (rtmpAddr.empty() || rtmpCode.empty() || obs_frontend_streaming_active())
		return false;

	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "server", rtmpAddr.c_str());
	obs_data_set_string(settings, "key", rtmpCode.c_str());
	obs_data_set_bool(settings, "use_auth", false);
	obs_service_t *service = obs_service_create("rtmp_custom", "default_service", settings, nullptr);
	obs_data_release(settings);
	if (!service)
		return false;

	// OBS keeps its own reference to the service it is given.
	obs_frontend_set_streaming_service(service);
	obs_frontend_save_streaming_service();
	obs_service_release(service);
	return true;
}

} // namespace Core
