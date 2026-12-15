#pragma once
#include <string>
#include <vector>
#include "json11/json11.hpp"

namespace Bili {
namespace {
const std::string APP_KEY = "aae92bc66f3edfab";
const std::string APP_SECRET = "af125a0d5279fd576c1b4418a3e8276d";
} // namespace

struct Config {
	std::string room_id;
	std::string csrf_token;
	std::string cookies;
	std::string mid;
	std::string title;
	// Hash of the stream OBS was last confirmed to be set up for, after the
	// "already set up" reminder was shown once. Never the stream key itself.
	std::string ready_notice;
	bool login_status = false;
	bool streaming = false;
	int part_id = 2;
	int area_id = 86;
};

struct RoomInfo {
	std::string title;
	int area_id = 0;
	int part_id = 0;
	bool live = false;
	bool valid = false;
};

enum class QrLoginStatus { Waiting, Scanned, Expired, Success, Error };

// Bilibili answers a start request with one of these when the broadcast needs a
// face verification first.
constexpr int FACE_AUTH_REQUIRED = 60024;
constexpr int FACE_AUTH_REQUIRED_ALT = 60043;

// Cookies are kept as one "name=value; name=value" string, like a Cookie header.
std::string cookieValue(const std::string &cookies, const std::string &name);
// Applies Set-Cookie pairs ("name=value; name=value") to a cookie string: a pair
// replaces the cookie of the same name, an empty value removes it.
void mergeCookies(std::string &cookies, const std::string &setCookies);

class BiliApi {
public:
	static void init();
	static void cleanup();
	// Gives the cookie string Bilibili's device identity (buvid3/buvid4/b_nut)
	// when it has none yet. Without it every request looks like it comes from an
	// unknown device, which makes the live risk control ask for face
	// verification far more often. Returns true when the cookies changed.
	static bool ensureDeviceId(std::string &cookies);
	static bool getQrCode(const std::string &cookies, std::string &qr_data, std::string &qr_key,
			      std::string &message);
	// `cookies` holds the device cookies on entry and the full session on success.
	static QrLoginStatus qrLogin(const std::string &qr_key, std::string &cookies, std::string &message);
	static bool checkLoginStatus(std::string &cookies, std::string &message, std::string &mid);
	static bool getRoomIdAndCsrf(std::string &cookies, std::string &room_id, std::string &csrf_token,
				     RoomInfo &room_info, std::string &message);
	// Reads the room's current title and partition. On failure `info` is invalid
	// and the caller keeps whatever it had cached.
	static bool getRoomInfo(std::string &cookies, const std::string &room_id, RoomInfo &info, std::string &message);
	static json11::Json getPartitionList(std::string &message);
	// Every call below updates `config.cookies` with what Bilibili sets, so the
	// caller can keep the session the way a browser would.
	static bool startLive(Config &config, std::string &rtmp_addr, std::string &rtmp_code, std::string &message,
			      int &error_code, std::string &face_url);
	static bool stopLive(Config &config, std::string &message);
	static bool updateRoomInfo(Config &config, std::string &message, const std::string &title = "",
				   int areaId = -1);
	static bool logout(const std::string &cookies, std::string &message);
	static std::vector<std::string> buildHeaders(const std::string &cookies);

private:
	static std::string appsign(const std::vector<std::pair<std::string, std::string>> &params,
				   const std::string &app_key, const std::string &app_sec);
};
} // namespace Bili
