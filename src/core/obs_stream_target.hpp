#pragma once
#include <string>

namespace Core {
// Reads the stream destination of the current OBS profile. It never writes the
// OBS stream settings, and the plugin never stores the stream key itself.
class ObsStreamTarget {
public:
	// True when OBS already streams to this Bilibili room: the stream key names
	// the same stream (streamname and key match; the per-start trid may differ)
	// and the server is a Bilibili ingest with the same path. Read-only.
	static bool matches(const std::string &rtmpAddr, const std::string &rtmpCode);
	// A one-way id of the stream a key belongs to (streamname and key; the
	// per-start trid is ignored), safe to store in the plugin config.
	static std::string streamId(const std::string &rtmpCode);
	// Exposed for tests.
	static bool sameStream(const std::string &serverA, const std::string &keyA, const std::string &serverB,
			       const std::string &keyB);
};
} // namespace Core
