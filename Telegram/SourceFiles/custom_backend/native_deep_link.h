/*
This file is part of FoxMes, an unofficial desktop application
based on Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/basic_types.h"

#include <optional>

class QUrl;
class QString;

namespace Window {
class SessionController;
} // namespace Window

namespace CustomBackend::DeepLinks {

void RegisterScheme();
[[nodiscard]] bool HandleStartUrl(const QUrl &url);
[[nodiscard]] bool StartUrlRequiresActivate(const QString &url);

[[nodiscard]] QString LocalizePostQuery(const QString &url);
[[nodiscard]] QString LocalizeInternalLink(const QString &url);
[[nodiscard]] QString InternalLinksDomain(
	const QString &domain,
	const QString &query);
[[nodiscard]] bool OpenChannelPostLink(
	Window::SessionController *controller,
	const QString &name,
	qint64 topicId,
	qint64 commentId,
	std::optional<TimeId> videoTimestamp,
	const QString &originalUrl);

}
