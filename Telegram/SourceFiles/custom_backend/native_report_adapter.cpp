#include "custom_backend/native_report_adapter.h"

#include "custom_backend/api_client.h"
#include "custom_backend/native_bridge.h"
#include "custom_backend/native_mtp_router.h"
#include "custom_backend/native_runtime.h"
#include "custom_backend/native_topic_channels.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_session.h"
#include "mtproto/details/mtproto_serialized_request.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>

namespace CustomBackend::Reports {
namespace {

using SerializedRequest = MTP::details::SerializedRequest;
using Mtp::Answer;
using Mtp::Reader;

struct Target {
	QString path;
	bool discussion = false;
	qint64 discussionPeerChannelId = 0;

	[[nodiscard]] explicit operator bool() const {
		return !path.isEmpty();
	}
};

[[nodiscard]] Target ResolvePeerTarget(
		not_null<Main::Session*> session,
		const MTPInputPeer &peer) {
	return peer.match([&](const MTPDinputPeerChannel &data) -> Target {
		const auto rawId = qint64(data.vchannel_id().v);
		if (rawId <= 0) {
			return {};
		}
		if (const auto sourceId = TopicChannels::ChannelOfDiscussion(rawId); sourceId > 0) {
			return {
				.path = u"/chats/%1/report"_q.arg(sourceId),
				.discussion = true,
				.discussionPeerChannelId = rawId,
			};
		}
		return { .path = u"/chats/%1/report"_q.arg(rawId) };
	}, [&](const MTPDinputPeerChannelFromMessage &data) -> Target {
		const auto rawId = qint64(data.vchannel_id().v);
		if (rawId <= 0) {
			return {};
		}
		if (const auto sourceId = TopicChannels::ChannelOfDiscussion(rawId); sourceId > 0) {
			return {
				.path = u"/chats/%1/report"_q.arg(sourceId),
				.discussion = true,
				.discussionPeerChannelId = rawId,
			};
		}
		return { .path = u"/chats/%1/report"_q.arg(rawId) };
	}, [&](const MTPDinputPeerUser &data) -> Target {
		const auto userId = qint64(data.vuser_id().v);
		if (userId <= 0) {
			return {};
		}
		if (const auto bridge = BridgeFor(session)) {
			if (const auto history = session->data().historyLoaded(peerFromUser(userId))) {
				if (const auto chatId = bridge->chatIdFor(history); chatId > 0) {
					return { .path = u"/chats/%1/report"_q.arg(chatId) };
				}
			}
		}
		return { .path = u"/users/%1/report"_q.arg(userId) };
	}, [&](const MTPDinputPeerUserFromMessage &data) -> Target {
		const auto userId = qint64(data.vuser_id().v);
		if (userId <= 0) {
			return {};
		}
		return { .path = u"/users/%1/report"_q.arg(userId) };
	}, [](const auto &) -> Target {
		return {};
	});
}

[[nodiscard]] Target ResolveChannelTarget(const MTPInputChannel &channel) {
	return channel.match([](const MTPDinputChannel &data) -> Target {
		const auto rawId = qint64(data.vchannel_id().v);
		if (rawId <= 0) {
			return {};
		}
		if (const auto sourceId = TopicChannels::ChannelOfDiscussion(rawId); sourceId > 0) {
			return {
				.path = u"/chats/%1/report"_q.arg(sourceId),
				.discussion = true,
				.discussionPeerChannelId = rawId,
			};
		}
		return { .path = u"/chats/%1/report"_q.arg(rawId) };
	}, [](const MTPDinputChannelFromMessage &data) -> Target {
		const auto rawId = qint64(data.vchannel_id().v);
		if (rawId <= 0) {
			return {};
		}
		if (const auto sourceId = TopicChannels::ChannelOfDiscussion(rawId); sourceId > 0) {
			return {
				.path = u"/chats/%1/report"_q.arg(sourceId),
				.discussion = true,
				.discussionPeerChannelId = rawId,
			};
		}
		return { .path = u"/chats/%1/report"_q.arg(rawId) };
	}, [](const MTPDinputChannelEmpty &) -> Target {
		return {};
	});
}

[[nodiscard]] qint64 ResolveDiscussionRootId(
		not_null<Main::Session*> session,
		const Target &target,
		const QVector<MTPint> &ids) {
	if (!target.discussion || target.discussionPeerChannelId <= 0 || ids.isEmpty()) {
		return 0;
	}
	const auto peerId = peerFromChannel(ChannelId(target.discussionPeerChannelId));
	const auto firstMsgId = MsgId(ids.front().v);
	if (const auto item = session->data().message(peerId, firstMsgId)) {
		if (const auto rootId = TopicChannels::RootOf(item); rootId > 0) {
			return qint64(rootId.bare);
		}
	}
	return 0;
}

[[nodiscard]] QString ReasonCode(const MTPReportReason &reason) {
	return reason.match([](const MTPDinputReportReasonSpam &) {
		return u"spam"_q;
	}, [](const MTPDinputReportReasonViolence &) {
		return u"violence"_q;
	}, [](const MTPDinputReportReasonPornography &) {
		return u"pornography"_q;
	}, [](const MTPDinputReportReasonChildAbuse &) {
		return u"child_abuse"_q;
	}, [](const MTPDinputReportReasonCopyright &) {
		return u"copyright"_q;
	}, [](const MTPDinputReportReasonFake &) {
		return u"fake"_q;
	}, [](const MTPDinputReportReasonIllegalDrugs &) {
		return u"illegal_drugs"_q;
	}, [](const MTPDinputReportReasonPersonalDetails &) {
		return u"personal_details"_q;
	}, [](const auto &) {
		return u"other"_q;
	});
}

[[nodiscard]] MTPReportResult ParseReportResult(const QJsonObject &obj) {
	const auto kind = obj.value(u"kind"_q).toString();
	if (kind == u"choose_option"_q) {
		auto options = QVector<MTPMessageReportOption>();
		for (const auto &entry : obj.value(u"options"_q).toArray()) {
			const auto item = entry.toObject();
			const auto id = item.value(u"id"_q).toString();
			const auto text = item.value(u"text"_q).toString();
			if (!id.isEmpty() && !text.isEmpty()) {
				options.push_back(MTP_messageReportOption(
					MTP_string(text),
					MTP_bytes(id.toUtf8())));
			}
		}
		return MTP_reportResultChooseOption(
			MTP_string(obj.value(u"title"_q).toString()),
			MTP_vector<MTPMessageReportOption>(std::move(options)));
	}
	if (kind == u"add_comment"_q) {
		using Flag = MTPDreportResultAddComment::Flag;
		const auto optional = obj.value(u"optional"_q).toBool();
		const auto option = obj.value(u"option"_q).toString();
		return MTP_reportResultAddComment(
			MTP_flags(optional ? Flag::f_optional : MTPDreportResultAddComment::Flags(0)),
			MTP_bytes(option.toUtf8()));
	}
	return MTP_reportResultReported();
}

void HandleMessagesReport(
		not_null<Main::Session*> session,
		not_null<ApiClient*> client,
		const Answer &answer,
		Reader &reader) {
	const auto peer = reader.read<MTPInputPeer>();
	const auto ids = reader.read<MTPVector<MTPint>>();
	const auto option = reader.read<MTPbytes>();
	const auto message = reader.read<MTPstring>();
	if (!reader.ok()) {
		answer.fail(u"INPUT_FETCH_ERROR"_q, 400);
		return;
	}

	const auto target = ResolvePeerTarget(session, peer);
	if (!target) {
		answer.fail(u"PEER_ID_INVALID"_q, 400);
		return;
	}

	auto messageIds = QJsonArray();
	for (const auto &id : ids.v) {
		messageIds.append(qint64(id.v));
	}

	auto body = QJsonObject{
		{ u"messageIds"_q, messageIds },
		{ u"option"_q, QString::fromUtf8(option.v) },
		{ u"comment"_q, qs(message) },
	};
	if (target.discussion) {
		body.insert(u"discussion"_q, true);
		if (const auto rootId = ResolveDiscussionRootId(session, target, ids.v); rootId > 0) {
			body.insert(u"threadRootId"_q, rootId);
		}
	}

	client->communityRequest("POST", target.path, body, [answer](
			const QJsonDocument &doc,
			const QString &error,
			int status) {
		if (!error.isEmpty() || status < 200 || status >= 300) {
			answer.fail(
				Mtp::ErrorType(doc, error, status, u"PEER_ID_INVALID"_q, u"CHANNEL_PRIVATE"_q),
				status > 0 ? status : 500);
			return;
		}
		answer.done(ParseReportResult(doc.object()));
	});
}

void HandleMessagesReportSpam(
		not_null<Main::Session*> session,
		not_null<ApiClient*> client,
		const Answer &answer,
		Reader &reader) {
	const auto peer = reader.read<MTPInputPeer>();
	if (!reader.ok()) {
		answer.fail(u"INPUT_FETCH_ERROR"_q, 400);
		return;
	}

	const auto target = ResolvePeerTarget(session, peer);
	if (!target) {
		answer.done(MTP_boolFalse());
		return;
	}

	const auto body = QJsonObject{
		{ u"reason"_q, u"spam"_q },
	};
	client->communityRequest("POST", target.path, body, [answer](
			const QJsonDocument &doc,
			const QString &error,
			int status) {
		if (!error.isEmpty() || status < 200 || status >= 300) {
			answer.fail(
				Mtp::ErrorType(doc, error, status, u"PEER_ID_INVALID"_q, u"CHANNEL_PRIVATE"_q),
				status > 0 ? status : 500);
			return;
		}
		answer.done(MTP_boolTrue());
	});
}

void HandleAccountReportPeer(
		not_null<Main::Session*> session,
		not_null<ApiClient*> client,
		const Answer &answer,
		Reader &reader) {
	const auto peer = reader.read<MTPInputPeer>();
	const auto reason = reader.read<MTPReportReason>();
	const auto message = reader.read<MTPstring>();
	if (!reader.ok()) {
		answer.fail(u"INPUT_FETCH_ERROR"_q, 400);
		return;
	}

	const auto target = ResolvePeerTarget(session, peer);
	if (!target) {
		answer.done(MTP_boolFalse());
		return;
	}

	const auto body = QJsonObject{
		{ u"reason"_q, ReasonCode(reason) },
		{ u"comment"_q, qs(message) },
	};
	client->communityRequest("POST", target.path, body, [answer](
			const QJsonDocument &doc,
			const QString &error,
			int status) {
		if (!error.isEmpty() || status < 200 || status >= 300) {
			answer.fail(
				Mtp::ErrorType(doc, error, status, u"PEER_ID_INVALID"_q, u"CHANNEL_PRIVATE"_q),
				status > 0 ? status : 500);
			return;
		}
		answer.done(MTP_boolTrue());
	});
}

void HandleChannelsReportSpam(
		not_null<Main::Session*> session,
		not_null<ApiClient*> client,
		const Answer &answer,
		Reader &reader) {
	const auto channel = reader.read<MTPInputChannel>();
	const auto participant = reader.read<MTPInputPeer>();
	const auto ids = reader.read<MTPVector<MTPint>>();
	if (!reader.ok()) {
		answer.fail(u"INPUT_FETCH_ERROR"_q, 400);
		return;
	}

	const auto target = ResolveChannelTarget(channel);
	if (!target) {
		answer.done(MTP_boolFalse());
		return;
	}

	auto messageIds = QJsonArray();
	for (const auto &id : ids.v) {
		messageIds.append(qint64(id.v));
	}

	auto body = QJsonObject{
		{ u"messageIds"_q, messageIds },
		{ u"reason"_q, u"spam"_q },
	};
	if (target.discussion) {
		body.insert(u"discussion"_q, true);
		if (const auto rootId = ResolveDiscussionRootId(session, target, ids.v); rootId > 0) {
			body.insert(u"threadRootId"_q, rootId);
		}
	}

	client->communityRequest("POST", target.path, body, [answer](
			const QJsonDocument &doc,
			const QString &error,
			int status) {
		if (!error.isEmpty() || status < 200 || status >= 300) {
			answer.fail(
				Mtp::ErrorType(doc, error, status, u"CHANNEL_INVALID"_q, u"CHANNEL_PRIVATE"_q),
				status > 0 ? status : 500);
			return;
		}
		answer.done(MTP_boolTrue());
	});
}

}

bool Intercepts(const SerializedRequest &request) {
	switch (Mtp::RequestType(request)) {
	case mtpc_messages_report:
	case mtpc_messages_reportSpam:
	case mtpc_account_reportPeer:
	case mtpc_channels_reportSpam:
		return true;
	default:
		return false;
	}
}

void Intercept(
		not_null<MTP::Instance*> instance,
		mtpRequestId requestId,
		const SerializedRequest &request) {
	const auto answer = Answer(instance, requestId);
	const auto session = Mtp::SessionFor(instance);
	const auto client = session ? &ClientFor(session) : nullptr;
	if (!session || !client) {
		answer.fail(u"AUTH_KEY_UNREGISTERED"_q, 401);
		return;
	}

	auto reader = Reader(request);
	switch (Mtp::RequestType(request)) {
	case mtpc_messages_report:
		HandleMessagesReport(session, client, answer, reader);
		return;
	case mtpc_messages_reportSpam:
		HandleMessagesReportSpam(session, client, answer, reader);
		return;
	case mtpc_account_reportPeer:
		HandleAccountReportPeer(session, client, answer, reader);
		return;
	case mtpc_channels_reportSpam:
		HandleChannelsReportSpam(session, client, answer, reader);
		return;
	default:
		answer.fail(u"METHOD_INVALID"_q, 400);
		return;
	}
}

}
