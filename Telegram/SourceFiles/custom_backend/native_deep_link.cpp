/*
This file is part of FoxMes, an unofficial desktop application
based on Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "custom_backend/native_deep_link.h"

#include "base/platform/base_platform_url_scheme.h"
#include "base/weak_ptr.h"
#include "core/application.h"
#include "core/file_utilities.h"
#include "core/launcher.h"
#include "core/version.h"
#include "custom_backend/api_client.h"
#include "custom_backend/native_bridge.h"
#include "custom_backend/native_community.h"
#include "custom_backend/native_runtime.h"
#include "data/data_channel.h"
#include "data/data_session.h"
#include "main/main_session.h"
#include "platform/platform_specific.h"
#include "window/window_controller.h"
#include "window/window_session_controller.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QRegularExpression>
#include <QtCore/QUrl>
#include <QtCore/QUrlQuery>

#include <crl/crl_on_main.h>

namespace CustomBackend::DeepLinks {
namespace {

[[nodiscard]] bool IsOpenRoute(const QUrl &url) {
	return (url.scheme() == u"foxmes"_q)
		&& (url.host() == u"open"_q)
		&& (url.path().isEmpty() || url.path() == u"/"_q)
		&& !url.hasQuery()
		&& !url.hasFragment();
}

} // namespace

void RegisterScheme() {
	const auto arguments = Core::Launcher::Instance().customWorkingDir()
		? u"-workdir \"%1\""_q.arg(cWorkingDir())
		: QString();

	base::Platform::RegisterUrlScheme(base::Platform::UrlSchemeDescriptor{
		.executable = Platform::ExecutablePathForShortcuts(),
		.arguments = arguments,
		.protocol = u"foxmes"_q,
		.protocolName = u"FoxMes Link"_q,
		.shortAppName = u"foxmes"_q,
		.longAppName = QCoreApplication::applicationName(),
		.displayAppName = AppName.utf16(),
		.displayAppDescription = u"FoxMes Desktop"_q,
	});
}

bool HandleStartUrl(const QUrl &url) {
	if (url.isLocalFile() || url.scheme() == u"interpret"_q) {
		return false;
	}
	if (url.scheme() == u"foxmes"_q && !IsOpenRoute(url)) {
		if (!Core::App().activePrimaryWindow()) {
			return false;
		}
		auto local = url;
		local.setScheme(u"tg"_q);
		Core::App().openLocalUrl(local.toString(), {});
	}
	return true;
}

QString LocalizePostQuery(const QString &url) {
	const auto buildPostQuery = [&](
			const QString &scheme,
			const QString &name,
			const QString &topicId,
			const QString &queryPart,
			const QString &fragmentPart) {
		const auto original = scheme.isEmpty()
			? (u"https://"_q + url)
			: url;
		QUrlQuery out;
		out.addQueryItem(u"name"_q, name);
		out.addQueryItem(u"topic"_q, topicId);
		if (!queryPart.isEmpty()) {
			const auto inQuery = QUrlQuery(queryPart);
			if (const auto ts = inQuery.queryItemValue(u"t"_q); !ts.isEmpty()) {
				out.addQueryItem(u"t"_q, ts);
			}
		}
		if (!fragmentPart.isEmpty()) {
			static const auto CommentRe = QRegularExpression(
				u"^comment-(\\d+)$"_q,
				QRegularExpression::CaseInsensitiveOption);
			if (const auto cm = CommentRe.match(fragmentPart); cm.hasMatch()) {
				out.addQueryItem(u"comment"_q, cm.captured(1));
			}
		}
		out.addQueryItem(u"url"_q, original);
		return out.toString(QUrl::FullyEncoded);
	};

	static const auto ChannelPost = QRegularExpression(
		u"^(https?://)?(www\\.)?(foxtail\\.ing|fxl\\.ru)/@([a-zA-Z0-9._-]+)/(\\d+)(?:-[^/?#]*)?/?(?:\\?([^#]*))?(?:#(.*))?$"_q,
		QRegularExpression::CaseInsensitiveOption);
	if (const auto m = ChannelPost.match(url); m.hasMatch()) {
		return buildPostQuery(
			m.captured(1),
			m.captured(4),
			m.captured(5),
			m.captured(6),
			m.captured(7));
	}
	if (DevInsecureTls()) {
		static const auto DevChannelPost = QRegularExpression(
			u"^(http://)(127\\.0\\.0\\.1|localhost):5173/@([a-zA-Z0-9._-]+)/(\\d+)(?:-[^/?#]*)?/?(?:\\?([^#]*))?(?:#(.*))?$"_q,
			QRegularExpression::CaseInsensitiveOption);
		if (const auto m = DevChannelPost.match(url); m.hasMatch()) {
			return buildPostQuery(
				m.captured(1),
				m.captured(3),
				m.captured(4),
				m.captured(5),
				m.captured(6));
		}
	}
	return QString();
}

QString LocalizeInternalLink(const QString &url) {
	if (DevInsecureTls()) {
		static const auto DevProfile = QRegularExpression(
			u"^(http://)(127\\.0\\.0\\.1|localhost):5173/@([a-zA-Z0-9._-]+/?(?:\\?[^#]*)?)$"_q,
			QRegularExpression::CaseInsensitiveOption);
		if (const auto m = DevProfile.match(url); m.hasMatch()) {
			return m.captured(1) + u"t.me/"_q + m.captured(3);
		}
	}
	static const auto Internal = QRegularExpression(
		u"^(https?://)?(www\\.)?(foxtail\\.ing|fxl\\.ru)/(@|(?=(addemoji|addstickers)/))(.+)$"_q,
		QRegularExpression::CaseInsensitiveOption);
	const auto match = Internal.match(url);
	return match.hasMatch()
		? (match.captured(1) + u"t.me/"_q + match.captured(6))
		: url;
}

[[nodiscard]] bool IsAllowedFallbackUrl(const QString &raw) {
	const auto parsed = QUrl(raw.trimmed());
	if (!parsed.isValid() || parsed.isRelative() || !parsed.userInfo().isEmpty()) {
		return false;
	}
	const auto scheme = parsed.scheme().toLower();
	if (scheme != u"https"_q && scheme != u"http"_q) {
		return false;
	}
	const auto host = parsed.host().toLower();
	if (host == u"foxtail.ing"_q
			|| host == u"www.foxtail.ing"_q
			|| host == u"fxl.ru"_q
			|| host == u"www.fxl.ru"_q) {
		return parsed.port(-1) == -1;
	}
	if (DevInsecureTls()
			&& scheme == u"http"_q
			&& (host == u"127.0.0.1"_q || host == u"localhost"_q)
			&& parsed.port(-1) == 5173) {
		return true;
	}
	return false;
}

bool OpenChannelPostLink(
		Window::SessionController *controller,
		const QString &name,
		qint64 topicId,
		qint64 commentId,
		std::optional<TimeId> videoTimestamp,
		const QString &originalUrl) {
	const auto safeUrl = IsAllowedFallbackUrl(originalUrl)
		? originalUrl.trimmed()
		: QString();
	const auto openInBrowser = [=] {
		if (!safeUrl.isEmpty()) {
			File::OpenUrl(safeUrl);
		}
	};
	const auto postMsgId = Community::ChannelMsgIdFromTopicId(topicId);
	if (!controller || name.isEmpty() || !postMsgId) {
		openInBrowser();
		return !safeUrl.isEmpty();
	}
	const auto session = &controller->session();
	if (!BridgeFor(session)) {
		openInBrowser();
		return !safeUrl.isEmpty();
	}
	const auto weak = base::make_weak(controller);
	const auto path = u"/resolve/"_q
		+ QString::fromLatin1(QUrl::toPercentEncoding(name));
	ClientFor(session).communityRequest("GET", path, {}, [=](
			QJsonDocument doc,
			QString error,
			int) {
		crl::on_main(weak, [=] {
			const auto strong = weak.get();
			if (!strong) {
				return;
			}
			if (!error.isEmpty() || !doc.isObject()) {
				openInBrowser();
				return;
			}
			const auto data = doc.object();
			const auto chat = data.value("chat").toObject();
			const auto chatId = chat.value("id").toVariant().toLongLong();
			if (chatId == 0 || !Community::IsChannel(chat)) {
				openInBrowser();
				return;
			}
			const auto bridge = BridgeFor(&strong->session());
			const auto channel = bridge
				? bridge->applyCommunityChat(chat, data.value("member").toBool())
				: nullptr;
			if (!channel) {
				openInBrowser();
				return;
			}
			auto params = Window::SectionShow(Window::SectionShow::Way::Forward);
			params.videoTimestamp = videoTimestamp;
			if (commentId > 0) {
				const auto commentMsgId = Community::DiscussionMsgIdFromCommentId(commentId);
				strong->showRepliesForMessage(
					channel->owner().history(channel),
					postMsgId,
					commentMsgId,
					params);
			} else {
				strong->showPeerHistory(channel, params, postMsgId);
			}
			strong->window().activate();
		});
	});
	return true;
}

QString InternalLinksDomain(const QString &domain, const QString &query) {
	static const auto SetLink = QRegularExpression(
		u"^(addemoji|addstickers)/"_q,
		QRegularExpression::CaseInsensitiveOption);
	return (domain.endsWith(u"/@"_q) && SetLink.match(query).hasMatch())
		? domain.chopped(1)
		: domain;
}

bool StartUrlRequiresActivate(const QString &url) {
	const auto parsed = QUrl(url);
	return (parsed.scheme() == u"foxmes"_q)
		|| parsed.isLocalFile()
		|| parsed.scheme() == u"interpret"_q;
}

}
