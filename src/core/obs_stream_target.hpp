#pragma once
#include <string>

namespace Core {
// Reads and (only when the user asks) writes the stream destination of the
// current OBS profile. The plugin never stores the stream key itself.
class ObsStreamTarget {
public:
	// True when OBS already streams to this Bilibili room: the stream key names
	// the same stream (streamname and key match; the per-start trid may differ)
	// and the server is a Bilibili ingest with the same path. Read-only.
	static bool matches(const std::string &rtmpAddr, const std::string &rtmpCode);
	// A short, key-free description of the current OBS stream destination.
	static std::string describeCurrent();
	// Replaces the OBS stream destination with a custom RTMP server and key and
	// saves it. Refuses while OBS is streaming.
	static bool apply(const std::string &rtmpAddr, const std::string &rtmpCode);
	// A one-way id of the stream a key belongs to (streamname and key; the
	// per-start trid is ignored), safe to store in the plugin config.
	static std::string streamId(const std::string &rtmpCode);
	// Exposed for tests.
	static bool sameStream(const std::string &serverA, const std::string &keyA, const std::string &serverB,
			       const std::string &keyB);
};
} // namespace Core
