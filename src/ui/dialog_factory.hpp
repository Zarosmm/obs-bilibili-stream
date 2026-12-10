#pragma once
#include <QWidget>
#include <QString>
#include <string>
#include <functional>
#include "json11/json11.hpp"

namespace UI {
class DialogFactory {
public:
	static void message(const QString &msg, const QString &title, QWidget *parent = nullptr);
	static QDialog *qrLogin(QWidget *parent, const std::string &qrData, const std::string &qrKey,
				const std::string &deviceCookies,
				std::function<void(const std::string &cookies)> onSuccess);
	static bool confirm(QWidget *parent, const QString &title, const QString &text, const QString &accept,
			    const QString &reject);
	// Shown after the room went live. When OBS already streams to this room the
	// stream key is not shown again; otherwise the server and key are copied to
	// the clipboard for the user to paste. The OBS settings are never written.
	static void streamStarted(QWidget *parent, const std::string &rtmpAddr, const std::string &rtmpCode);
	// Returns true when the user finished the verification and wants to retry.
	static bool faceAuth(QWidget *parent, const std::string &faceUrl, const QString &detail, bool retried);
	static QDialog *roomSettings(QWidget *parent, const std::string &roomUrl, const std::string &currentTitle,
				     int currentAreaId, int currentPartId, const json11::Json &partitionData,
				     const QString &partitionError,
				     std::function<void(const std::string &title)> onTitleApply,
				     std::function<void(int areaId, int partId)> onPartitionApply);
};
} // namespace UI
