#include "bilibili_api.hpp"
#include "http_client.hpp"
#include "md5.hpp"
#include <curl/curl.h>
#include <algorithm>
#include <charconv>
#include <limits>
#include <sstream>
#include <QUrl>
#include <QUrlQuery>
#include "plugin_utils.hpp"
#include "util/base.h"

namespace Bili {
// Response text, URLs and headers can contain credentials or account details.
// Only the operation and the error code go to the log; Bilibili's own text is
// shown to the user, because a bare number tells them nothing.
static bool apiError(const char *operation, int code, const std::string &detail, std::string &message)
{
	obs_log(LOG_WARNING, "%s失败，Bilibili 错误码: %d", operation, code);
	if (detail.empty())
		message = std::string(operation) + "失败，Bilibili 错误码: " + std::to_string(code);
	else
		message = std::string(operation) + "失败：" + detail + "（错误码 " + std::to_string(code) + "）";
	return false;
}

static bool readResponse(const char *operation, const Http::HttpResponse &response, json11::Json &json,
			 std::string &message)
{
	if (response.status != 200) {
		obs_log(LOG_WARNING, "%s失败，HTTP 状态: %ld，超时: %d", operation, response.status,
			static_cast<int>(response.timeout));
		message = std::string(operation) + (response.timeout       ? "超时，请重试"
						    : response.status == 0 ? "失败，请检查网络连接"
						    : response.status == 412
							    ? "失败：请求被 Bilibili 风控拦截（HTTP 412），请稍后再试"
							    : "失败，HTTP 状态: " + std::to_string(response.status));
		return false;
	}

	std::string error;
	json = json11::Json::parse(response.data, error);
	if (!error.empty() || !json["code"].is_number()) {
		obs_log(LOG_WARNING, "%s失败，响应格式无效", operation);
		message = std::string(operation) + "失败，Bilibili 响应格式无效";
		return false;
	}
	return json["code"].int_value() == 0 ||
	       apiError(operation, json["code"].int_value(), json["message"].string_value(), message);
}

static std::string trim(const std::string &text)
{
	const auto begin = text.find_first_not_of(" \t\r\n");
	if (begin == std::string::npos)
		return {};
	const auto end = text.find_last_not_of(" \t\r\n");
	return text.substr(begin, end - begin + 1);
}

// Area ids arrive as numbers in get_info and as strings in getList. Reject
// anything that is not a positive whole number so a malformed field cannot
// replace a known-good partition.
static bool parseAreaId(const json11::Json &value, int &id)
{
	if (value.is_number()) {
		const double number = value.number_value();
		if (!(number > 0) || number > std::numeric_limits<int>::max() ||
		    static_cast<double>(static_cast<int>(number)) != number)
			return false;
		id = static_cast<int>(number);
		return true;
	}
	if (!value.is_string())
		return false;
	const std::string text = value.string_value();
	int parsed = 0;
	const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
	if (result.ec != std::errc() || result.ptr != text.data() + text.size() || parsed <= 0)
		return false;
	id = parsed;
	return true;
}

static bool parseRoomInfo(const json11::Json &data, RoomInfo &info, std::string &message)
{
	RoomInfo parsed;
	const std::string title = data["title"].string_value();
	if (!data["title"].is_string() || trim(title).empty() || !parseAreaId(data["area_id"], parsed.area_id) ||
	    !parseAreaId(data["parent_area_id"], parsed.part_id)) {
		obs_log(LOG_WARNING, "获取直播间信息失败，响应缺少标题或分区");
		message = "获取直播间信息失败，Bilibili 响应缺少标题或分区";
		return false;
	}
	parsed.title = title;
	parsed.live = data["live_status"].int_value() == 1;
	parsed.valid = true;
	info = parsed;
	return true;
}

static std::vector<std::pair<std::string, std::string>> parseCookies(const std::string &cookies)
{
	std::vector<std::pair<std::string, std::string>> pairs;
	size_t start = 0;
	while (start <= cookies.size()) {
		size_t end = cookies.find(';', start);
		if (end == std::string::npos)
			end = cookies.size();
		const std::string item = trim(cookies.substr(start, end - start));
		const size_t eq = item.find('=');
		if (eq != std::string::npos && eq > 0)
			pairs.emplace_back(trim(item.substr(0, eq)), trim(item.substr(eq + 1)));
		start = end + 1;
	}
	return pairs;
}

std::string cookieValue(const std::string &cookies, const std::string &name)
{
	for (const auto &pair : parseCookies(cookies)) {
		if (pair.first == name)
			return pair.second;
	}
	return {};
}

void mergeCookies(std::string &cookies, const std::string &setCookies)
{
	if (setCookies.empty())
		return;
	auto pairs = parseCookies(cookies);
	for (const auto &update : parseCookies(setCookies)) {
		auto it = std::find_if(pairs.begin(), pairs.end(),
				       [&update](const auto &pair) { return pair.first == update.first; });
		// Bilibili clears a cookie by setting it empty (or to "deleted").
		const bool remove = update.second.empty() || update.second == "deleted";
		if (it != pairs.end()) {
			if (remove)
				pairs.erase(it);
			else
				it->second = update.second;
		} else if (!remove) {
			pairs.push_back(update);
		}
	}
	std::string merged;
	for (const auto &pair : pairs) {
		if (!merged.empty())
			merged += "; ";
		merged += pair.first + "=" + pair.second;
	}
	cookies = merged;
}

static bool hasSession(const std::string &cookies)
{
	return !cookieValue(cookies, "SESSDATA").empty() && !cookieValue(cookies, "bili_jct").empty() &&
	       !cookieValue(cookies, "DedeUserID").empty();
}

// Normalizes a verification link from the start response: protocol-relative
// and http links are upgraded to https; anything else is rejected.
// bilibili:// deep links are kept, because they still scan in the app.
static std::string normalizeFaceAuthUrl(const std::string &raw)
{
	const std::string value = trim(raw);
	if (value.rfind("https://", 0) == 0 || value.rfind("bilibili://", 0) == 0)
		return value;
	if (value.rfind("//", 0) == 0)
		return "https:" + value;
	if (value.rfind("http://", 0) == 0)
		return "https://" + value.substr(7);
	return {};
}

static std::string faceAuthUrlFromData(const json11::Json &data)
{
	static const char *const keys[] = {"qr",       "qrcode",        "qrcode_url", "qr_url",
					   "face_url", "face_auth_url", "jump_url",   "url"};
	auto pick = [](const json11::Json &object) {
		for (const char *key : keys) {
			const std::string url = normalizeFaceAuthUrl(object[key].string_value());
			if (!url.empty())
				return url;
		}
		return std::string();
	};
	std::string url = pick(data);
	for (const char *key : {"face_auth", "face_auth_info", "auth", "qr_info"}) {
		if (!url.empty())
			break;
		if (data[key].is_object())
			url = pick(data[key]);
	}
	return url;
}

static const std::vector<std::string> default_headers = {
	"Accept: application/json, text/plain, */*",
	"Accept-Language: zh-CN,zh;q=0.9,en;q=0.8,en-GB;q=0.7,en-US;q=0.6",
	"Content-Type: application/x-www-form-urlencoded; charset=UTF-8",
	"Origin: https://link.bilibili.com",
	"Referer: https://link.bilibili.com/p/center/index",
	"Sec-Ch-Ua: \"Microsoft Edge\";v=\"129\", \"Not=A?Brand\";v=\"8\", \"Chromium\";v=\"129\"",
	"Sec-Ch-Ua-Mobile: ?0",
	"Sec-Ch-Ua-Platform: \"Windows\"",
	"Sec-Fetch-Dest: empty",
	"Sec-Fetch-Mode: cors",
	"Sec-Fetch-Site: same-site",
	"User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/129.0.0.0 Safari/537.36"};

std::vector<std::string> BiliApi::buildHeaders(const std::string &cookies)
{
	std::vector<std::string> headers = default_headers;
	if (!cookies.empty()) {
		headers.push_back("Cookie: " + cookies);
	}
	return headers;
}

std::string BiliApi::appsign(const std::vector<std::pair<std::string, std::string>> &params, const std::string &app_key,
			     const std::string &app_sec)
{
	std::vector<std::pair<std::string, std::string>> sorted_params = params;
	sorted_params.emplace_back("appkey", app_key);
	std::sort(sorted_params.begin(), sorted_params.end());

	std::ostringstream query;
	for (size_t i = 0; i < sorted_params.size(); ++i) {
		if (i > 0)
			query << "&";
		query << sorted_params[i].first << "=" << sorted_params[i].second;
	}
	std::string query_str = query.str() + app_sec;

	unsigned char digest[16];
	Crypto::MD5Context ctx;
	Crypto::md5Init(&ctx);
	Crypto::md5Update(&ctx, reinterpret_cast<const unsigned char *>(query_str.c_str()), query_str.length());
	Crypto::md5Final(digest, &ctx);

	char md5_hex[33];
	for (int i = 0; i < 16; ++i) {
		snprintf(&md5_hex[i * 2], 3, "%02x", digest[i]);
	}
	md5_hex[32] = '\0';
	sorted_params.emplace_back("sign", md5_hex);

	query.str("");
	for (size_t i = 0; i < sorted_params.size(); ++i) {
		if (i > 0)
			query << "&";
		query << sorted_params[i].first << "=" << sorted_params[i].second;
	}
	return query.str();
}

// Requests that carry the session keep whatever Bilibili sets on the way back,
// as a browser would; otherwise refreshed cookies are silently lost.
static Http::HttpResponse getWithCookies(const std::string &url, std::string &cookies)
{
	auto response = Http::HttpClient::get(url, BiliApi::buildHeaders(cookies));
	mergeCookies(cookies, response.cookies);
	return response;
}

static Http::HttpResponse postWithCookies(const std::string &url, const std::string &data, std::string &cookies)
{
	auto response = Http::HttpClient::post(url, data, BiliApi::buildHeaders(cookies));
	mergeCookies(cookies, response.cookies);
	return response;
}

void BiliApi::init()
{
	Http::HttpClient::init();
}

void BiliApi::cleanup()
{
	Http::HttpClient::cleanup();
}

bool BiliApi::ensureDeviceId(std::string &cookies)
{
	if (!cookieValue(cookies, "buvid3").empty())
		return false;

	auto response = Http::HttpClient::get("https://api.bilibili.com/x/frontend/finger/spi", default_headers);
	json11::Json json;
	std::string message;
	if (!readResponse("获取设备标识", response, json, message))
		return false;
	const auto buvid3 = json["data"]["b_3"].string_value();
	const auto buvid4 = json["data"]["b_4"].string_value();
	if (buvid3.empty())
		return false;

	std::string device = "buvid3=" + buvid3;
	if (!buvid4.empty())
		device += "; buvid4=" + buvid4;
	if (cookieValue(cookies, "b_nut").empty())
		device += "; b_nut=" + std::to_string(static_cast<long long>(time(nullptr)));
	mergeCookies(cookies, device);
	return true;
}

bool BiliApi::getQrCode(const std::string &cookies, std::string &qr_data, std::string &qr_key, std::string &message)
{
	auto response = Http::HttpClient::get("https://passport.bilibili.com/x/passport-login/web/qrcode/generate",
					      buildHeaders(cookies));
	json11::Json json;
	if (!readResponse("获取登录二维码", response, json, message))
		return false;

	qr_data = json["data"]["url"].string_value();
	qr_key = json["data"]["qrcode_key"].string_value();
	if (qr_data.empty() || qr_key.empty()) {
		message = "获取登录二维码失败，Bilibili 响应缺少二维码数据";
		return false;
	}
	return true;
}

QrLoginStatus BiliApi::qrLogin(const std::string &qr_key, std::string &cookies, std::string &message)
{
	const auto url = "https://passport.bilibili.com/x/passport-login/web/qrcode/poll?qrcode_key=" + qr_key;
	// Keep the device cookies the QR code was requested with, so the session
	// starts out on the same device.
	std::string jar = cookies;
	auto response = Http::HttpClient::get(url, buildHeaders(jar));
	json11::Json json;
	if (!readResponse("检查扫码状态", response, json, message))
		return QrLoginStatus::Error;

	const auto &data = json["data"];
	if (!data["code"].is_number()) {
		message = "检查扫码状态失败，Bilibili 响应格式无效";
		return QrLoginStatus::Error;
	}
	const int code = data["code"].int_value();
	switch (code) {
	case 86101:
		return QrLoginStatus::Waiting;
	case 86090:
		return QrLoginStatus::Scanned;
	case 86038:
		return QrLoginStatus::Expired;
	case 0:
		break;
	default:
		apiError("检查扫码状态", code, data["message"].string_value(), message);
		return QrLoginStatus::Error;
	}

	mergeCookies(jar, response.cookies);
	if (!hasSession(jar)) {
		const auto loginUrl = data["url"].string_value();
		const auto target = QUrl::fromEncoded(QByteArray::fromStdString(loginUrl), QUrl::StrictMode);
		const auto host = target.host();
		// The ticket contains login credentials. Restrict the secondary request to
		// known Bilibili passport hosts. HttpClient does not follow redirects.
		if (target.isValid() && target.scheme() == QStringLiteral("https") && target.userInfo().isEmpty() &&
		    target.port(443) == 443 &&
		    (host == QStringLiteral("passport.biligame.com") ||
		     host == QStringLiteral("passport.bilibili.com")) &&
		    target.path() == QStringLiteral("/x/passport-login/web/crossDomain")) {
			mergeCookies(jar,
				     Http::HttpClient::get(target.toEncoded().toStdString(), default_headers).cookies);
		}

		// Older responses carry the cookies directly in the success URL.
		if (!hasSession(jar)) {
			const QUrlQuery query(target);
			const auto session = query.queryItemValue(QStringLiteral("SESSDATA"), QUrl::FullyEncoded);
			const auto csrf = query.queryItemValue(QStringLiteral("bili_jct"), QUrl::FullyEncoded);
			const auto user = query.queryItemValue(QStringLiteral("DedeUserID"), QUrl::FullyEncoded);
			if (!session.isEmpty() && !csrf.isEmpty() && !user.isEmpty())
				mergeCookies(jar, "SESSDATA=" + session.toStdString() + "; bili_jct=" +
							  csrf.toStdString() + "; DedeUserID=" + user.toStdString());
		}
	}
	if (!hasSession(jar)) {
		obs_log(LOG_WARNING, "扫码登录响应缺少登录凭据");
		message = "扫码登录失败，请关闭窗口后重新扫码";
		return QrLoginStatus::Error;
	}
	cookies = jar;
	return QrLoginStatus::Success;
}

bool BiliApi::checkLoginStatus(std::string &cookies, std::string &message, std::string &mid)
{
	auto response = getWithCookies("https://api.bilibili.com/x/web-interface/nav", cookies);
	json11::Json json;
	if (!readResponse("检查登录状态", response, json, message))
		return false;

	bool is_login = json["data"]["isLogin"].bool_value();
	if (is_login) {
		mid = std::to_string(static_cast<long long>(json["data"]["mid"].number_value()));
	}
	message = "检查登录状态: " + std::string(is_login ? "已登录" : "未登录");
	return is_login;
}

bool BiliApi::getRoomIdAndCsrf(std::string &cookies, std::string &room_id, std::string &csrf_token, RoomInfo &room_info,
			       std::string &message)
{
	if (cookies.empty()) {
		obs_log(LOG_ERROR, "Cookies 为空");
		message = "Cookies 为空";
		return false;
	}

	const std::string dede_user_id = cookieValue(cookies, "DedeUserID");
	if (dede_user_id.empty()) {
		obs_log(LOG_ERROR, "无法从 Cookies 中提取 DedeUserID");
		message = "无法从 Cookies 中提取 DedeUserID";
		return false;
	}

	std::string url = "https://api.live.bilibili.com/room/v2/Room/room_id_by_uid?uid=" + dede_user_id;
	auto response = getWithCookies(url, cookies);
	json11::Json json;
	if (!readResponse("获取直播间", response, json, message))
		return false;

	const auto room = json["data"]["room_id"].number_value();
	csrf_token = cookieValue(cookies, "bili_jct");
	if (room <= 0 || csrf_token.empty()) {
		message = "无法获取有效的直播间或登录凭据";
		return false;
	}
	room_id = std::to_string(static_cast<long long>(room));

	// The same response carries the title, partition and live state (a room may
	// have been started from another device or before OBS restarted). A failure
	// here is not fatal: the room is still usable and the cached values stay.
	std::string ignored;
	getRoomInfo(cookies, room_id, room_info, ignored);
	return true;
}

bool BiliApi::getRoomInfo(std::string &cookies, const std::string &room_id, RoomInfo &info, std::string &message)
{
	info = RoomInfo{};
	if (room_id.empty()) {
		message = "无法获取直播间信息，直播间尚未就绪";
		return false;
	}
	auto response =
		getWithCookies("https://api.live.bilibili.com/room/v1/Room/get_info?room_id=" + room_id, cookies);
	json11::Json json;
	if (!readResponse("获取直播间信息", response, json, message))
		return false;
	return parseRoomInfo(json["data"], info, message);
}

json11::Json BiliApi::getPartitionList(std::string &message)
{
	auto response = Http::HttpClient::get("https://api.live.bilibili.com/room/v1/Area/getList", default_headers);
	json11::Json json;
	if (!readResponse("获取直播分区", response, json, message))
		return {};

	if (!json["data"].is_array() || json["data"].array_items().empty()) {
		message = "Bilibili 未返回可用的直播分区";
		return {};
	}
	return json["data"];
}

bool BiliApi::startLive(Config &config, std::string &rtmp_addr, std::string &rtmp_code, std::string &message,
			int &error_code, std::string &face_url)
{
	error_code = 0;
	if (config.room_id.empty() || config.csrf_token.empty()) {
		message = "直播间尚未就绪，请重新扫码登录";
		return false;
	}

	std::vector<std::pair<std::string, std::string>> version_params = {{"system_version", "2"},
									   {"ts", std::to_string(time(nullptr))}};
	std::string version_query = appsign(version_params, APP_KEY, APP_SECRET);
	std::string version_url =
		"https://api.live.bilibili.com/xlive/app-blink/v1/liveVersionInfo/getHomePageLiveVersion?" +
		version_query;

	ensureDeviceId(config.cookies);
	auto version_response = getWithCookies(version_url, config.cookies);
	json11::Json json;
	if (!readResponse("获取直播版本信息", version_response, json, message))
		return false;

	long build = json["data"]["build"].int_value();
	std::string curr_version = json["data"]["curr_version"].string_value();
	if (build == 0 || curr_version.empty()) {
		obs_log(LOG_ERROR, "无效的 build 或 curr_version");
		message = "无效的 build 或 curr_version";
		return false;
	}

	std::vector<std::pair<std::string, std::string>> start_params = {{"room_id", config.room_id},
									 {"platform", "pc_link"},
									 {"area_v2", std::to_string(config.area_id)},
									 {"backup_stream", "0"},
									 {"csrf_token", config.csrf_token},
									 {"csrf", config.csrf_token},
									 {"build", std::to_string(build)},
									 {"version", curr_version},
									 {"ts", std::to_string(time(nullptr))}};
	std::string start_data = appsign(start_params, APP_KEY, APP_SECRET);

	auto response =
		postWithCookies("https://api.live.bilibili.com/room/v1/Room/startLive", start_data, config.cookies);
	json = {};
	if (!readResponse("开始直播", response, json, message)) {
		error_code = json["code"].int_value();
		if (error_code == FACE_AUTH_REQUIRED || error_code == FACE_AUTH_REQUIRED_ALT) {
			face_url = faceAuthUrlFromData(json["data"]);
			// 60043 usually comes without a link; the live face-verification page
			// for this account is the one the plugin has always shown as a QR code.
			if (face_url.empty() && !config.mid.empty())
				face_url = "https://www.bilibili.com/blackboard/live/"
					   "face-auth-middle.html?source_event=400&mid=" +
					   config.mid;
		}
		return false;
	}

	rtmp_addr = json["data"]["rtmp"]["addr"].string_value();
	rtmp_code = json["data"]["rtmp"]["code"].string_value();
	if (rtmp_addr.empty() || rtmp_code.empty()) {
		obs_log(LOG_ERROR, "无法解析 RTMP 地址或推流码");
		message = "开播请求成功，但未获取到推流地址，请稍后重试";
		return false;
	}

	return true;
}

bool BiliApi::stopLive(Config &config, std::string &message)
{
	std::string data = "room_id=" + config.room_id + "&platform=pc_link&csrf_token=" + config.csrf_token +
			   "&csrf=" + config.csrf_token;
	auto response = postWithCookies("https://api.live.bilibili.com/room/v1/Room/stopLive", data, config.cookies);
	json11::Json json;
	return readResponse("停止直播", response, json, message);
}

bool BiliApi::updateRoomInfo(Config &config, std::string &message, const std::string &title, int areaId)
{
	if (title.empty() && areaId < 0) {
		message = "无可更新内容";
		return false;
	}

	std::string data = "room_id=" + config.room_id + "&platform=pc_link";
	if (!title.empty()) {
		char *escaped = curl_easy_escape(nullptr, title.c_str(), 0);
		data += "&title=";
		if (!escaped) {
			message = "无法编码直播间标题";
			return false;
		}
		data += escaped;
		curl_free(escaped);
	}
	if (areaId >= 0) {
		data += "&area_id=" + std::to_string(areaId);
	}
	data += "&csrf_token=" + config.csrf_token + "&csrf=" + config.csrf_token;
	auto response = postWithCookies("https://api.live.bilibili.com/room/v1/Room/update", data, config.cookies);
	json11::Json json;
	return readResponse("更新直播间信息", response, json, message);
}

bool BiliApi::logout(const std::string &cookies, std::string &message)
{
	const std::string csrf = cookieValue(cookies, "bili_jct");
	if (csrf.empty())
		return true;
	auto response = Http::HttpClient::post("https://passport.bilibili.com/login/exit/v2", "biliCSRF=" + csrf,
					       buildHeaders(cookies));
	json11::Json json;
	return readResponse("退出登录", response, json, message);
}
} // namespace Bili
