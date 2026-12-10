#include "ui/dialog_factory.hpp"
#include <obs-frontend-api.h>
#include <QDialog>
#include <QLabel>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QComboBox>
#include <QTimer>
#include <QApplication>
#include <QClipboard>
#include <QCheckBox>
#include <QDeadlineTimer>
#include <QFormLayout>
#include <QMessageBox>
#include <QMimeData>
#include <charconv>
#include "core/qr_generator.hpp"
#include "core/obs_stream_target.hpp"
#include "bilibili_api.hpp"
#include "http_client.hpp"
#include <memory>

namespace UI {

// The Bilibili API sometimes returns area ids as JSON strings and sometimes as
// numbers; accept both shapes and never throw, so a malformed payload cannot
// escape a Qt signal handler (an exception there terminates the process).
static bool parseAreaId(const json11::Json &value, int &id)
{
	const std::string text = value.is_string() ? value.string_value() : value.dump();
	if (text.empty())
		return false;

	int parsed = 0;
	auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
	if (result.ec != std::errc() || result.ptr != text.data() + text.size())
		return false;

	id = parsed;
	return true;
}

// Shared state of the asynchronous QR login poll: the timer callback only starts
// a new request when the previous one has finished, and stops for good once the
// dialog is closed.
struct QrPollState {
	std::string qrKey;
	std::string deviceCookies;
	QDeadlineTimer expires{180000};
	int consecutiveErrors = 0;
	bool inFlight = false;
	bool stopped = false;
};

struct QrLoginResult {
	Bili::QrLoginStatus status = Bili::QrLoginStatus::Error;
	std::string cookies;
	std::string message;
};

static QDialog *createBaseDialog(const QString &title, QWidget *parent)
{
	QDialog *dialog = new QDialog(parent);
	dialog->setWindowTitle(title);
	new QVBoxLayout(dialog);
	return dialog;
}

void DialogFactory::message(const QString &msg, const QString &title, QWidget *parent)
{
	QDialog *dialog = createBaseDialog(title, parent ? parent : (QWidget *)obs_frontend_get_main_window());
	QVBoxLayout *layout = (QVBoxLayout *)dialog->layout();
	auto *label = new QLabel(msg);
	label->setTextFormat(Qt::PlainText);
	label->setWordWrap(true);
	layout->addWidget(label);
	QPushButton *confirm = new QPushButton("确认");
	layout->addWidget(confirm);
	QObject::connect(confirm, &QPushButton::clicked, dialog, &QDialog::accept);
	QObject::connect(dialog, &QDialog::finished, dialog, &QDialog::deleteLater);
	dialog->exec();
}

QDialog *DialogFactory::qrLogin(QWidget *parent, const std::string &qrData, const std::string &qrKey,
				const std::string &deviceCookies,
				std::function<void(const std::string &cookies)> onSuccess)
{
	QDialog *dialog = createBaseDialog("Bilibili 登录二维码", parent);
	QVBoxLayout *layout = (QVBoxLayout *)dialog->layout();

	QLabel *qrLabel = new QLabel();
	QPixmap pixmap = Core::QrGenerator::generate(qrData);
	if (pixmap.isNull()) {
		dialog->deleteLater();
		message(QStringLiteral("无法生成二维码，请重新扫码"), QStringLiteral("扫码登录"), parent);
		return nullptr;
	}
	qrLabel->setPixmap(pixmap);
	qrLabel->setAlignment(Qt::AlignCenter);
	layout->addWidget(qrLabel);
	auto *status = new QLabel(QStringLiteral("请使用手机 Bilibili App 扫码"));
	status->setTextFormat(Qt::PlainText);
	status->setWordWrap(true);
	status->setAlignment(Qt::AlignCenter);
	layout->addWidget(status);

	auto *close = new QPushButton(QStringLiteral("关闭"));
	layout->addWidget(close);
	QObject::connect(close, &QPushButton::clicked, dialog, &QDialog::reject);

	auto *timer = new QTimer(dialog);
	auto state = std::make_shared<QrPollState>();
	state->qrKey = qrKey;
	state->deviceCookies = deviceCookies;
	const auto stopPolling = [state, timer, qrLabel, status](const QString &text) {
		state->stopped = true;
		timer->stop();
		qrLabel->clear();
		status->setText(text);
	};
	const auto expired = QStringLiteral("二维码已过期，请关闭此窗口后重新扫码");

	QObject::connect(timer, &QTimer::timeout, dialog, [=]() {
		if (state->expires.hasExpired() && !state->inFlight) {
			stopPolling(expired);
			return;
		}
		if (state->stopped || state->inFlight)
			return;
		state->inFlight = true;

		auto result = std::make_shared<QrLoginResult>();
		Http::HttpClient::runAsync(
			dialog,
			[state, result]() {
				result->cookies = state->deviceCookies;
				result->status = Bili::BiliApi::qrLogin(state->qrKey, result->cookies, result->message);
			},
			[=]() {
				state->inFlight = false;
				if (state->stopped)
					return;

				using Bili::QrLoginStatus;
				if (result->status != QrLoginStatus::Error)
					state->consecutiveErrors = 0;

				switch (result->status) {
				case QrLoginStatus::Waiting:
					status->setText(QStringLiteral("请使用手机 Bilibili App 扫码"));
					break;
				case QrLoginStatus::Scanned:
					status->setText(QStringLiteral("已扫码，请在手机上确认登录"));
					break;
				case QrLoginStatus::Expired:
					stopPolling(expired);
					break;
				case QrLoginStatus::Success:
					state->stopped = true;
					timer->stop();
					if (onSuccess)
						onSuccess(result->cookies);
					dialog->accept();
					break;
				case QrLoginStatus::Error:
					if (++state->consecutiveErrors >= 3) {
						const auto error = result->message.empty()
									   ? QStringLiteral("无法检查扫码状态")
									   : QString::fromUtf8(result->message);
						stopPolling(error + QStringLiteral("。请关闭此窗口后重试"));
					} else {
						status->setText(QStringLiteral("暂时无法检查扫码状态，正在重试…"));
					}
					break;
				}
			});
	});

	QObject::connect(dialog, &QDialog::finished, dialog, [state, timer, dialog]() {
		state->stopped = true;
		timer->stop();
		dialog->deleteLater();
	});

	timer->start(2000);
	dialog->exec();
	return dialog;
}

bool DialogFactory::confirm(QWidget *parent, const QString &title, const QString &text, const QString &accept,
			    const QString &reject)
{
	QMessageBox box(parent ? parent : (QWidget *)obs_frontend_get_main_window());
	box.setIcon(QMessageBox::Question);
	box.setWindowTitle(title);
	box.setText(text);
	box.setTextFormat(Qt::PlainText);
	auto *yes = box.addButton(accept, QMessageBox::AcceptRole);
	auto *no = box.addButton(reject, QMessageBox::RejectRole);
	box.setDefaultButton(no);
	box.exec();
	return box.clickedButton() == yes;
}

// Copies text to the clipboard. A stream key stays in the local clipboard
// history (Win+V) but is kept out of the cloud clipboard sync.
static void copyText(const QString &text, bool secret)
{
	auto *data = new QMimeData();
	data->setText(text);
#ifdef _WIN32
	if (secret)
		data->setData(QStringLiteral("application/x-qt-windows-mime;value=\"CanUploadToCloudClipboard\""),
			      QByteArray(4, '\0'));
#else
	(void)secret;
#endif
	QApplication::clipboard()->setMimeData(data);
}

void DialogFactory::streamStarted(QWidget *parent, const std::string &rtmpAddr, const std::string &rtmpCode)
{
	auto *dialog = createBaseDialog(QStringLiteral("Bilibili 直播已开启"), parent);
	auto *layout = static_cast<QVBoxLayout *>(dialog->layout());

	auto *status = new QLabel();
	status->setWordWrap(true);
	status->setTextFormat(Qt::PlainText);
	layout->addWidget(status);

	// Server and key, folded away once OBS already has them.
	auto *details = new QWidget();
	auto *detailsLayout = new QVBoxLayout(details);
	detailsLayout->setContentsMargins(0, 0, 0, 0);
	auto *form = new QFormLayout();
	detailsLayout->addLayout(form);
	auto addCopyRow = [dialog, form](const QString &label, const QString &value, bool secret) {
		auto *row = new QHBoxLayout();
		auto *field = new QLineEdit(value);
		field->setReadOnly(true);
		if (secret)
			field->setEchoMode(QLineEdit::Password);
		auto *copy = new QPushButton(QStringLiteral("复制"));
		copy->setAccessibleName(QStringLiteral("复制") + label);
		copy->setAutoDefault(false);
		row->addWidget(field, 1);
		row->addWidget(copy);
		form->addRow(label, row);
		QObject::connect(copy, &QPushButton::clicked, dialog, [copy, field, secret]() {
			copyText(field->text(), secret);
			copy->setText(QStringLiteral("已复制"));
			QTimer::singleShot(1500, copy, [copy]() { copy->setText(QStringLiteral("复制")); });
		});
		return field;
	};
	addCopyRow(QStringLiteral("服务器地址"), QString::fromStdString(rtmpAddr), false);
	auto *keyField = addCopyRow(QStringLiteral("推流码"), QString::fromStdString(rtmpCode), true);
	auto *showKey = new QCheckBox(QStringLiteral("显示推流码"));
	QObject::connect(showKey, &QCheckBox::toggled, keyField, [keyField](bool visible) {
		keyField->setEchoMode(visible ? QLineEdit::Normal : QLineEdit::Password);
	});
	detailsLayout->addWidget(showKey);
	layout->addWidget(details);

	auto *buttons = new QHBoxLayout();
	auto *toggleDetails = new QPushButton(QStringLiteral("查看推流信息"));
	auto *apply = new QPushButton(QStringLiteral("填入 OBS…"));
	apply->setToolTip(QStringLiteral("把服务器和推流码写入 OBS「设置 → 推流」，替换当前的推流设置"));
	auto *startStreaming = new QPushButton(QStringLiteral("开始推流"));
	auto *close = new QPushButton(QStringLiteral("关闭"));
	for (auto *button : {toggleDetails, apply, startStreaming, close})
		button->setAutoDefault(false);
	buttons->addWidget(toggleDetails);
	buttons->addStretch(1);
	buttons->addWidget(apply);
	buttons->addWidget(startStreaming);
	buttons->addWidget(close);
	layout->addLayout(buttons);

#ifdef _WIN32
	const QString pasteHint = QStringLiteral("按 Win+V 可从剪贴板历史中分别选择，");
#else
	const QString pasteHint;
#endif
	const QString notReadyText =
		QStringLiteral("OBS 的推流设置还不是这个直播间。已把服务器地址和推流码依次复制到剪贴板，") + pasteHint +
		QStringLiteral("粘贴到「设置 → 推流 → 自定义」即可（直接 Ctrl+V 粘贴的是推流码）。"
			       "没有开启剪贴板历史时，请用下面的「复制」按钮；也可以点「填入 OBS」由插件替你填写。");
	const auto refresh = [=]() {
		const bool ready = Core::ObsStreamTarget::matches(rtmpAddr, rtmpCode);
		const bool streaming = obs_frontend_streaming_active();
		if (ready && streaming)
			status->setText(QStringLiteral("OBS 正在推流到这个直播间。"));
		else if (ready)
			status->setText(QStringLiteral("OBS 的推流设置已经是这个直播间，无需再复制推流码。"
						       "点「开始推流」即可。"));
		else if (streaming)
			status->setText(
				QStringLiteral("OBS 正在推流到其他地址。停止推流后，在「设置 → 推流 → 自定义」中"
					       "填入下面的服务器和推流码。"));
		else
			status->setText(notReadyText);
		details->setVisible(!ready);
		toggleDetails->setVisible(ready);
		apply->setVisible(!ready);
		apply->setEnabled(!streaming);
		startStreaming->setVisible(!streaming);
		startStreaming->setEnabled(ready);
		(ready && !streaming ? startStreaming : close)->setDefault(true);
		(ready && !streaming ? startStreaming : close)->setFocus();
		dialog->adjustSize();
	};

	QObject::connect(toggleDetails, &QPushButton::clicked, dialog, [details, toggleDetails, dialog]() {
		details->setVisible(!details->isVisible());
		toggleDetails->setText(details->isVisible() ? QStringLiteral("隐藏推流信息")
							    : QStringLiteral("查看推流信息"));
		dialog->adjustSize();
	});
	QObject::connect(apply, &QPushButton::clicked, dialog, [=]() {
		const QString current = QString::fromStdString(Core::ObsStreamTarget::describeCurrent());
		if (!confirm(dialog, QStringLiteral("填入 OBS 推流设置"),
			     QStringLiteral("这会把 OBS 当前配置文件的推流设置\n\n%1\n\n替换为 B 站的服务器和推流码，"
					    "并立即保存。以后要换回，需要在「设置 → 推流」中手动修改。")
				     .arg(current),
			     QStringLiteral("替换"), QStringLiteral("取消")))
			return;
		if (!Core::ObsStreamTarget::apply(rtmpAddr, rtmpCode)) {
			message(QStringLiteral("无法写入 OBS 推流设置，请手动复制粘贴。"), QStringLiteral("填入 OBS"),
				dialog);
			return;
		}
		refresh();
	});
	QObject::connect(startStreaming, &QPushButton::clicked, dialog, [dialog]() {
		if (!obs_frontend_streaming_active())
			obs_frontend_streaming_start();
		dialog->accept();
	});
	QObject::connect(close, &QPushButton::clicked, dialog, &QDialog::accept);
	QObject::connect(dialog, &QDialog::finished, dialog, &QDialog::deleteLater);

	refresh();
	// Put both values on the clipboard right away, server first and key last,
	// so each one is a separate entry in the clipboard history. Only when OBS
	// is not set up yet; nothing is copied once it already streams to this room.
	if (!Core::ObsStreamTarget::matches(rtmpAddr, rtmpCode)) {
		copyText(QString::fromStdString(rtmpAddr), false);
		QTimer::singleShot(800, qApp, [rtmpCode]() { copyText(QString::fromStdString(rtmpCode), true); });
	}
	dialog->setMinimumWidth(460);
	dialog->exec();
}

bool DialogFactory::faceAuth(QWidget *parent, const std::string &faceUrl, const QString &detail, bool retried)
{
	QDialog *dialog = createBaseDialog(QStringLiteral("开播前需要人脸认证"), parent);
	QVBoxLayout *layout = (QVBoxLayout *)dialog->layout();

	QString text;
	if (retried)
		text = QStringLiteral("B 站还没有确认认证结果。如果刚完成认证，请稍等几秒再点「重新开播」。\n\n");
	text += faceUrl.empty()
			? QStringLiteral("B 站要求这次开播前先完成人脸认证，但没有返回认证链接。"
					 "请按下方 B 站的提示完成认证，然后回到这里点「重新开播」。")
			: QStringLiteral("B 站要求这次开播前先完成人脸认证。请用手机 Bilibili App 扫描下面的二维码"
					 "完成认证，然后点「重新开播」。");
	auto *tip = new QLabel(text);
	tip->setTextFormat(Qt::PlainText);
	tip->setWordWrap(true);
	layout->addWidget(tip);

	if (!faceUrl.empty()) {
		auto *qrLabel = new QLabel();
		QPixmap pixmap = Core::QrGenerator::generate(faceUrl);
		if (pixmap.isNull())
			qrLabel->setText(QStringLiteral("二维码生成失败，请在手机 Bilibili App 中完成认证"));
		else
			qrLabel->setPixmap(pixmap);
		qrLabel->setAlignment(Qt::AlignCenter);
		layout->addWidget(qrLabel);
	}

	auto *note = new QLabel(QStringLiteral("部分分区按 B 站规定每次开播都需要认证，插件无法跳过；"
					       "每天的认证次数有限，请不要反复扫码。") +
				(detail.isEmpty() ? QString() : QStringLiteral("\nB 站提示：") + detail));
	note->setTextFormat(Qt::PlainText);
	note->setWordWrap(true);
	note->setEnabled(false);
	layout->addWidget(note);

	auto *buttons = new QHBoxLayout();
	auto *cancel = new QPushButton(QStringLiteral("取消"));
	auto *retry = new QPushButton(QStringLiteral("重新开播"));
	retry->setDefault(true);
	buttons->addStretch(1);
	buttons->addWidget(cancel);
	buttons->addWidget(retry);
	layout->addLayout(buttons);

	QObject::connect(retry, &QPushButton::clicked, dialog, &QDialog::accept);
	QObject::connect(cancel, &QPushButton::clicked, dialog, &QDialog::reject);
	dialog->setMinimumWidth(380);
	const bool accepted = dialog->exec() == QDialog::Accepted;
	dialog->deleteLater();
	return accepted;
}

QDialog *DialogFactory::roomSettings(QWidget *parent, const std::string &roomUrl, const std::string &currentTitle,
				     int currentAreaId, int currentPartId, const json11::Json &partitionData,
				     const QString &partitionError,
				     std::function<void(const std::string &title)> onTitleApply,
				     std::function<void(int areaId, int partId)> onPartitionApply)
{
	QDialog *dialog = createBaseDialog("更新直播间信息", parent);
	QVBoxLayout *layout = (QVBoxLayout *)dialog->layout();

	layout->addWidget(
		new QLabel(QString("直播间: https://live.bilibili.com/%1").arg(QString::fromStdString(roomUrl))));

	QLineEdit *titleInput = new QLineEdit(QString::fromStdString(currentTitle));
	QPushButton *confirmTitle = new QPushButton("确认");
	QHBoxLayout *titleRow = new QHBoxLayout();
	titleRow->addWidget(new QLabel("直播间标题:"));
	titleRow->addWidget(titleInput);
	titleRow->addWidget(confirmTitle);
	layout->addLayout(titleRow);

	QComboBox *partCombo = new QComboBox();
	QComboBox *areaCombo = new QComboBox();
	QPushButton *confirmPartition = new QPushButton("确认");
	QHBoxLayout *partitionRow = new QHBoxLayout();
	partitionRow->addWidget(new QLabel("直播间分区:"));
	partitionRow->addWidget(partCombo);
	partitionRow->addWidget(areaCombo);
	partitionRow->addWidget(confirmPartition);
	layout->addLayout(partitionRow);

	struct Part {
		int id;
		std::string name;
		std::vector<json11::Json> list;
	};
	std::vector<Part> parts;
	if (partitionData.is_array()) {
		for (const auto &item : partitionData.array_items()) {
			parts.push_back(
				{item["id"].int_value(), item["name"].string_value(), item["list"].array_items()});
		}
	}

	size_t selectedPartIndex = 0;
	for (size_t i = 0; i < parts.size(); ++i) {
		partCombo->addItem(QString::fromStdString(parts[i].name), parts[i].id);
		if (parts[i].id == currentPartId)
			selectedPartIndex = i;
	}
	partCombo->setCurrentIndex(static_cast<int>(selectedPartIndex));

	auto updateAreaCombo = [=](int partIndex) {
		areaCombo->clear();
		if (partIndex >= 0 && static_cast<size_t>(partIndex) < parts.size() && !parts[partIndex].list.empty()) {
			size_t selectedAreaIndex = 0;
			for (size_t i = 0; i < parts[partIndex].list.size(); ++i) {
				int id = 0;
				if (!parseAreaId(parts[partIndex].list[i]["id"], id) || id <= 0)
					continue;
				QString name = QString::fromStdString(parts[partIndex].list[i]["name"].string_value());
				areaCombo->addItem(name, id);
				if (id == currentAreaId)
					selectedAreaIndex = static_cast<size_t>(areaCombo->count() - 1);
			}
			areaCombo->setCurrentIndex(static_cast<int>(selectedAreaIndex));
		}
		areaCombo->setEnabled(areaCombo->count() > 0);
		confirmPartition->setEnabled(areaCombo->count() > 0);
	};
	updateAreaCombo(partCombo->currentIndex());
	partCombo->setEnabled(partCombo->count() > 0);
	if (!partitionError.isEmpty()) {
		auto *error = new QLabel(partitionError);
		error->setTextFormat(Qt::PlainText);
		error->setWordWrap(true);
		layout->addWidget(error);
	}
	confirmTitle->setEnabled(!titleInput->text().trimmed().isEmpty());
	QObject::connect(titleInput, &QLineEdit::textChanged, confirmTitle,
			 [confirmTitle](const QString &text) { confirmTitle->setEnabled(!text.trimmed().isEmpty()); });
	QObject::connect(partCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), updateAreaCombo);

	QObject::connect(confirmTitle, &QPushButton::clicked, [=]() {
		std::string newTitle = titleInput->text().trimmed().toUtf8().constData();
		if (!newTitle.empty() && onTitleApply) {
			onTitleApply(newTitle);
		}
	});

	QObject::connect(confirmPartition, &QPushButton::clicked, [=]() {
		if (onPartitionApply && areaCombo->currentIndex() >= 0) {
			onPartitionApply(areaCombo->currentData().toInt(), partCombo->currentData().toInt());
		}
	});

	QPushButton *closeBtn = new QPushButton("关闭");
	layout->addWidget(closeBtn);
	QObject::connect(closeBtn, &QPushButton::clicked, dialog, &QDialog::accept);

	QObject::connect(dialog, &QDialog::finished, dialog, &QDialog::deleteLater);
	dialog->exec();
	return dialog;
}

} // namespace UI
