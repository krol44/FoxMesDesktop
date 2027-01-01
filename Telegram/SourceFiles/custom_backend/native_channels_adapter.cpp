/*
This file is part of FoxMes Desktop.
*/
#include "custom_backend/native_channels_adapter.h"

#include "base/debug_log.h"
#include "base/unixtime.h"
#include "base/weak_ptr.h"
#include "custom_backend/api_client.h"
#include "custom_backend/native_bridge.h"
#include "custom_backend/native_community.h"
#include "custom_backend/native_reactions_adapter.h"
#include "custom_backend/native_mtp_router.h"
#include "custom_backend/native_runtime.h"
#include "data/data_channel.h"
#include "data/data_session.h"
#include "main/main_session.h"
#include "mtproto/details/mtproto_serialized_request.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QUrl>
#include <QtCore/QUrlQuery>
#include <QtCore/QUuid>

#include <crl/crl_on_main.h>

namespace CustomBackend::Channels {
namespace {

using SerializedRequest = MTP::details::SerializedRequest;
using Mtp::Answer;
using Mtp::Reader;

struct Context {
	base::weak_ptr<Main::Session> session;
	ApiClient *client = nullptr;
	Answer answer;
	qint64 me = 0;
};

[[nodiscard]] NativeBridge *BridgeOf(const Context &context) {
	const auto session = context.session.get();
	return session ? BridgeFor(session) : nullptr;
}

[[nodiscard]] ChannelId RawChannelId(const MTPInputChannel &channel) {
	return channel.match([](const MTPDinputChannel &data) {
		return ChannelId(data.vchannel_id().v);
	}, [](const MTPDinputChannelFromMessage &data) {
		return ChannelId(data.vchannel_id().v);
	}, [](const MTPDinputChannelEmpty &) {
		return ChannelId(0);
	});
}

[[nodiscard]] ChannelId RawChannelId(const MTPInputPeer &peer) {
	return peer.match([](const MTPDinputPeerChannel &data) {
		return ChannelId(data.vchannel_id().v);
	}, [](const MTPDinputPeerChannelFromMessage &data) {
		return ChannelId(data.vchannel_id().v);
	}, [](const auto &) {
		return ChannelId(0);
	});
}

[[nodiscard]] qint64 ChatId(const MTPInputChannel &channel) {
	return Community::WireIdFromChannelId(RawChannelId(channel));
}

[[nodiscard]] qint64 ChatId(const MTPInputPeer &peer) {
	return Community::WireIdFromChannelId(RawChannelId(peer));
}

[[nodiscard]] qint64 UserIdOf(const MTPInputPeer &peer, qint64 me) {
	return peer.match([](const MTPDinputPeerUser &data) {
		return qint64(data.vuser_id().v);
	}, [](const MTPDinputPeerUserFromMessage &data) {
		return qint64(data.vuser_id().v);
	}, [&](const MTPDinputPeerSelf &) {
		return me;
	}, [](const auto &) {
		return qint64(0);
	});
}

[[nodiscard]] qint64 UserIdOf(const MTPInputUser &user, qint64 me) {
	return user.match([](const MTPDinputUser &data) {
		return qint64(data.vuser_id().v);
	}, [](const MTPDinputUserFromMessage &data) {
		return qint64(data.vuser_id().v);
	}, [&](const MTPDinputUserSelf &) {
		return me;
	}, [](const auto &) {
		return qint64(0);
	});
}

[[nodiscard]] QString OperationId() {
	return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

[[nodiscard]] QString ChatPath(qint64 chatId, const QString &tail = QString()) {
	return u"/chats/%1%2"_q.arg(chatId).arg(tail);
}

[[nodiscard]] MTPUpdates Updates(
		QVector<MTPUpdate> list = {},
		QVector<MTPChat> chats = {}) {
	return MTP_updates(
		MTP_vector<MTPUpdate>(std::move(list)),
		MTP_vector<MTPUser>(),
		MTP_vector<MTPChat>(std::move(chats)),
		MTP_int(base::unixtime::now()),
		MTP_int(0));
}

void Request(
		const Context &context,
		const QByteArray &method,
		const QString &path,
		const QJsonObject &body,
		Fn<void(QJsonObject)> done,
		Fn<QString(QString)> upstreamError = nullptr) {
	const auto answer = context.answer;
	context.client->communityRequest(method, path, body, [=](
			QJsonDocument doc,
			QString error,
			int status) {
		if (!error.isEmpty()) {
			auto type = Mtp::ErrorType(
				doc,
				error,
				status,
				u"CHANNEL_INVALID"_q,
				u"CHAT_ADMIN_REQUIRED"_q);
			if (upstreamError) {
				type = upstreamError(type);
			}
			LOG(("FoxMes Channels: %1 %2 failed, status %3, error %4").arg(
				QString::fromLatin1(method),
				path,
				QString::number(status),
				type));
			answer.fail(type, (status >= 400 && status < 600) ? status : 400);
			return;
		}
		done(doc.object());
	});
}

void Reapply(const Context &context, qint64 chatId) {
	crl::on_main([session = context.session, chatId] {
		if (const auto strong = session.get()) {
			if (const auto bridge = BridgeFor(strong)) {
				bridge->reapplyCommunityChat(chatId);
			}
		}
	});
}

void MergeProfile(const Context &context, const QJsonObject &profile) {
	if (const auto bridge = BridgeOf(context)) {
		bridge->applyCommunityProfile(profile);
	}
}

[[nodiscard]] TimeId TtlFor(const Context &context, const QJsonObject &chat) {
	const auto session = context.session.get();
	const auto chatId = chat.value("id").toVariant().toLongLong();
	if (!session || chatId == 0) {
		return 0;
	}
	return AutoDeletePeriod(session->data().channel(Community::ChannelIdFromWireId(chatId)), chat);
}

[[nodiscard]] MTPmessages_ChatFull FullFor(
		const Context &context,
		not_null<NativeBridge*> bridge,
		const QJsonObject &chat) {
	const auto chatId = chat.value("id").toVariant().toLongLong();
	return MTP_messages_chatFull(
		Community::ChannelFull(
			&bridge->session(),
			chat,
			context.me,
			bridge->communityNotifySettings(chatId, chat),
			TtlFor(context, chat)),
		MTP_vector<MTPChat>(),
		MTP_vector<MTPUser>());
}


void GetFullChannel(const Context &context, Reader &reader) {
	const auto input = reader.read<MTPInputChannel>();
	const auto rawCh = RawChannelId(input);
	const auto chatId = ChatId(input);
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	if (rawCh && Community::IsChannelDiscussionId(rawCh)) {
		const auto bridge = BridgeOf(context);
		if (!bridge) {
			context.answer.fail(u"CHANNEL_INVALID"_q);
			return;
		}
		const auto parentWireId = Community::ParentWireIdFromDiscussion(rawCh);
		const auto parent = bridge->communityChat(parentWireId);
		QJsonObject discussionChat;
		discussionChat.insert("id", qint64(rawCh.bare));
		discussionChat.insert("type", u"group"_q);
		discussionChat.insert("discussion_of", parentWireId);
		discussionChat.insert("linked_chat_id", parentWireId);
		discussionChat.insert("participants_count", parent.value("participants_count").toInt());
		context.answer.done(FullFor(context, bridge, discussionChat));
		Reapply(context, qint64(rawCh.bare));
		return;
	}
	const auto answer = context.answer;
	context.client->communityRequest("GET", ChatPath(chatId), {}, [=](
			QJsonDocument doc,
			QString error,
			int) {
		const auto bridge = BridgeOf(context);
		if (!bridge) {
			answer.fail(u"CHANNEL_INVALID"_q);
			return;
		}
		auto chat = doc.object();
		if (error.isEmpty()) {
			const auto member = bridge->hasChat(peerFromChannel(Community::ChannelIdFromWireId(chatId)));
			bridge->applyCommunityChat(chat, member);
			if (const auto enriched = bridge->communityChat(chatId); !enriched.isEmpty()) {
				chat = enriched;
			}
		} else {
			chat = bridge->communityChat(chatId);
			if (chat.isEmpty()) {
				answer.fail(u"CHANNEL_PRIVATE"_q);
				return;
			}
		}
		answer.done(FullFor(context, bridge, chat));
		Reapply(context, chatId);
	});
}

void GetChannels(const Context &context, Reader &reader) {
	const auto list = reader.read<MTPVector<MTPInputChannel>>();
	const auto bridge = BridgeOf(context);
	if (!reader.ok() || !bridge) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	auto chats = std::make_shared<QVector<MTPChat>>();
	auto missing = QList<qint64>();
	for (const auto &input : list.v) {
		const auto chatId = ChatId(input);
		const auto rawCh = RawChannelId(input);
		if (chatId == 0 || Community::IsChannelDiscussionId(rawCh)) {
			continue;
		}
		const auto chat = bridge->communityChat(chatId);
		if (!chat.isEmpty()) {
			const auto member = bridge->hasChat(peerFromChannel(Community::ChannelIdFromWireId(chatId)));
			chats->push_back(Community::Channel(chat, context.me, member));
			Reapply(context, chatId);
		} else {
			missing.push_back(chatId);
		}
	}
	if (missing.isEmpty()) {
		context.answer.done(MTP_messages_chats(MTP_vector<MTPChat>(*chats)));
		return;
	}
	const auto remaining = std::make_shared<int>(missing.size());
	const auto answer = context.answer;
	const auto me = context.me;
	for (const auto chatId : missing) {
		context.client->communityRequest("GET", ChatPath(chatId), {}, [context, chats, remaining, answer, me, chatId](
				QJsonDocument doc,
				QString error,
				int) {
			if (error.isEmpty() && doc.isObject()) {
				const auto chat = doc.object();
				if (const auto b = BridgeOf(context)) {
					const auto member = b->hasChat(peerFromChannel(Community::ChannelIdFromWireId(chatId)));
					b->applyCommunitySearchResult(chat, member);
					chats->push_back(Community::Channel(chat, me, member));
				}
			}
			if (--(*remaining) == 0) {
				answer.done(MTP_messages_chats(MTP_vector<MTPChat>(*chats)));
			}
		});
	}
}

void GetParticipants(const Context &context, Reader &reader) {
	const auto inputChannel = reader.read<MTPInputChannel>();
	const auto rawCh = RawChannelId(inputChannel);
	const auto chatId = Community::WireIdFromChannelId(rawCh);
	const auto filter = reader.read<MTPChannelParticipantsFilter>();
	const auto offset = reader.read<MTPint>().v;
	const auto limit = reader.read<MTPint>().v;
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	if (Community::IsChannelDiscussionId(rawCh)) {
		context.answer.done(MTP_channels_channelParticipants(
			MTP_int(0),
			MTP_vector<MTPChannelParticipant>(),
			MTP_vector<MTPChat>(),
			MTP_vector<MTPUser>()));
		return;
	}
	auto query = QUrlQuery();
	filter.match([&](const MTPDchannelParticipantsRecent &) {
		query.addQueryItem(u"filter"_q, u"recent"_q);
	}, [&](const MTPDchannelParticipantsAdmins &) {
		query.addQueryItem(u"filter"_q, u"admins"_q);
	}, [&](const MTPDchannelParticipantsKicked &) {
		query.addQueryItem(u"filter"_q, u"kicked"_q);
	}, [&](const MTPDchannelParticipantsBots &) {
		query.addQueryItem(u"filter"_q, u"bots"_q);
	}, [&](const MTPDchannelParticipantsBanned &) {
		query.addQueryItem(u"filter"_q, u"banned"_q);
	}, [&](const MTPDchannelParticipantsSearch &data) {
		query.addQueryItem(u"filter"_q, u"search"_q);
		query.addQueryItem(u"q"_q, qs(data.vq()));
	}, [&](const MTPDchannelParticipantsContacts &data) {
		query.addQueryItem(u"filter"_q, u"search"_q);
		query.addQueryItem(u"q"_q, qs(data.vq()));
	}, [&](const MTPDchannelParticipantsMentions &data) {
		query.addQueryItem(u"filter"_q, u"search"_q);
		query.addQueryItem(u"q"_q, qs(data.vq().value_or_empty()));
	});
	query.addQueryItem(u"offset"_q, QString::number(offset));
	query.addQueryItem(u"limit"_q, QString::number(limit));
	const auto path = ChatPath(chatId, u"/members?"_q
		+ query.toString(QUrl::FullyEncoded));
	const auto answer = context.answer;
	const auto me = context.me;
	Request(context, "GET", path, {}, [=](QJsonObject data) {
		const auto bridge = BridgeOf(context);
		auto list = QVector<MTPChannelParticipant>();
		for (const auto &entry : data.value("items").toArray()) {
			const auto member = entry.toObject();
			if (bridge) {
				bridge->ensureUser(member.value("user").toObject(), false);
			}
			list.push_back(Community::Participant(member, me));
		}
		answer.done(MTP_channels_channelParticipants(
			MTP_int(data.value("count").toInt()),
			MTP_vector<MTPChannelParticipant>(list),
			MTP_vector<MTPChat>(),
			MTP_vector<MTPUser>()));
	});
}

void GetParticipant(const Context &context, Reader &reader) {
	const auto inputChannel = reader.read<MTPInputChannel>();
	const auto rawCh = RawChannelId(inputChannel);
	const auto chatId = Community::WireIdFromChannelId(rawCh);
	const auto userId = UserIdOf(reader.read<MTPInputPeer>(), context.me);
	if (!reader.ok() || chatId == 0 || userId <= 0) {
		context.answer.fail(u"PARTICIPANT_ID_INVALID"_q);
		return;
	}
	if (Community::IsChannelDiscussionId(rawCh)) {
		context.answer.fail(u"USER_NOT_PARTICIPANT"_q);
		return;
	}
	const auto answer = context.answer;
	const auto me = context.me;
	Request(context, "GET", ChatPath(chatId, u"/members/%1"_q.arg(userId)), {}, [=](
			QJsonObject member) {
		if (const auto bridge = BridgeOf(context)) {
			bridge->ensureUser(member.value("user").toObject(), false);
		}
		answer.done(MTP_channels_channelParticipant(
			Community::Participant(member, me),
			MTP_vector<MTPChat>(),
			MTP_vector<MTPUser>()));
	});
}

void CreateChannel(const Context &context, Reader &reader) {
	const auto flags = reader.flags();
	const auto title = qs(reader.read<MTPstring>());
	const auto about = qs(reader.read<MTPstring>());
	if (!reader.ok()) {
		context.answer.fail(u"CHAT_TITLE_EMPTY"_q);
		return;
	}
	const auto broadcast = (flags & (1 << 0)) != 0;
	const auto answer = context.answer;
	const auto me = context.me;
	Request(context, "POST", u"/chats"_q, {
		{ "type", broadcast ? u"channel"_q : u"group"_q },
		{ "title", title },
		{ "about", about },
		{ "operation_id", OperationId() },
	}, [=](QJsonObject chat) {
		const auto chatId = chat.value("id").toVariant().toLongLong();
		if (const auto bridge = BridgeOf(context)) {
			bridge->applyCommunityChat(chat);
		}
		answer.done(Updates(
			{ MTP_updateChannel(MTP_long(qint64(Community::ChannelIdFromWireId(chatId).bare))) },
			{ Community::Channel(chat, me) }));
		Reapply(context, chatId);
	});
}

void Patch(
		const Context &context,
		qint64 chatId,
		QJsonObject body,
		Fn<void()> done) {
	body.insert("operation_id", OperationId());
	Request(context, "PATCH", ChatPath(chatId), body, [=](QJsonObject profile) {
		MergeProfile(context, profile);
		done();
	});
}

void EditTitle(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	const auto title = qs(reader.read<MTPstring>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Patch(context, chatId, { { "title", title } }, [=] {
		answer.done(Updates());
	});
}

void EditAbout(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	const auto about = qs(reader.read<MTPstring>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"PEER_ID_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Patch(context, chatId, { { "about", about } }, [=] {
		answer.done(MTP_boolTrue());
	});
}

void EditPhoto(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	const auto photo = reader.read<MTPInputChatPhoto>();
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	} else if (photo.type() != mtpc_inputChatPhotoEmpty) {
		context.answer.fail(u"PHOTO_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Request(context, "DELETE", ChatPath(chatId, u"/photo"_q), {}, [=](
			QJsonObject profile) {
		MergeProfile(context, profile);
		answer.done(Updates());
	});
}

void TogglePreHistoryHidden(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	const auto enabled = reader.read<MTPBool>();
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Patch(context, chatId, { { "history_hidden", mtpIsTrue(enabled) } }, [=] {
		answer.done(Updates());
	});
}

void ToggleSignatures(const Context &context, Reader &reader) {
	const auto flags = reader.flags();
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Patch(context, chatId, { { "signatures", (flags & (1 << 0)) != 0 } }, [=] {
		answer.done(Updates());
	});
}

void SetAvailableReactions(const Context &context, Reader &reader) {
	const auto flags = reader.flags();
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	const auto reactions = reader.read<MTPChatReactions>();
	const auto limit = (flags & (1 << 0)) ? reader.read<MTPint>().v : 0;
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"PEER_ID_INVALID"_q);
		return;
	}
	auto setting = QJsonObject{ { "limit", limit } };
	reactions.match([&](const MTPDchatReactionsNone &) {
		setting.insert("type", u"none"_q);
	}, [&](const MTPDchatReactionsAll &) {
		setting.insert("type", u"all"_q);
	}, [&](const MTPDchatReactionsSome &data) {
		auto ids = QJsonArray();
		const auto isChannel = Community::IsChannelWireId(chatId);
		for (const auto &reaction : data.vreactions().v) {
			const auto id = isChannel
				? Reactions::ChannelCatalogIdFor(context.session.get(), reaction)
				: Reactions::CatalogIdFor(context.session.get(), reaction);
			if (id) {
				ids.push_back(double(id));
			}
		}
		setting.insert("type", u"some"_q);
		setting.insert("ids", ids);
	});
	const auto answer = context.answer;
	Patch(context, chatId, { { "reactions", setting } }, [=] {
		answer.done(Updates());
	});
}

void CheckUsername(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	const auto name = qs(reader.read<MTPstring>());
	if (!reader.ok()) {
		context.answer.fail(u"USERNAME_INVALID"_q);
		return;
	}
	auto query = QUrlQuery();
	query.addQueryItem(u"name"_q, name);
	if (chatId != 0) {
		query.addQueryItem(u"chat_id"_q, QString::number(chatId));
	}
	const auto answer = context.answer;
	Request(
		context,
		"GET",
		u"/public-names/check?"_q + query.toString(QUrl::FullyEncoded),
		{},
		[=](QJsonObject data) {
			if (data.value("available").toBool()) {
				answer.done(MTP_boolTrue());
			} else if (data.value("reason").toString() == u"USERNAME_INVALID"_q) {
				answer.fail(u"USERNAME_INVALID"_q);
			} else {
				answer.done(MTP_boolFalse());
			}
		});
}

void SetUsername(const Context &context, qint64 chatId, const QString &name) {
	const auto answer = context.answer;
	Request(context, "PUT", ChatPath(chatId, u"/username"_q), {
		{ "username", name },
		{ "operation_id", OperationId() },
	}, [=](QJsonObject profile) {
		MergeProfile(context, profile);
		answer.done(MTP_boolTrue());
	});
}

void UpdateUsername(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	const auto name = qs(reader.read<MTPstring>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	SetUsername(context, chatId, name);
}

void DeactivateAllUsernames(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	SetUsername(context, chatId, QString());
}

void AcceptUsernames(const Context &context, Reader &) {
	context.answer.done(MTP_boolTrue());
}

void InviteToChannel(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	const auto users = reader.read<MTPVector<MTPInputUser>>();
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	auto ids = QJsonArray();
	for (const auto &user : users.v) {
		if (const auto id = UserIdOf(user, context.me)) {
			ids.push_back(id);
		}
	}
	const auto answer = context.answer;
	Request(context, "POST", ChatPath(chatId, u"/members"_q), {
		{ "user_ids", ids },
		{ "operation_id", OperationId() },
	}, [=](QJsonObject) {
		answer.done(MTP_messages_invitedUsers(
			Updates(),
			MTP_vector<MTPMissingInvitee>()));
	});
}

void EditBanned(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	const auto userId = UserIdOf(reader.read<MTPInputPeer>(), context.me);
	const auto rights = reader.read<MTPChatBannedRights>();
	if (!reader.ok() || chatId == 0 || userId <= 0) {
		context.answer.fail(u"PARTICIPANT_ID_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	if (!rights.data().is_view_messages()) {
		answer.fail(u"RIGHT_FORBIDDEN"_q);
		return;
	}
	auto query = QUrlQuery();
	query.addQueryItem(u"operation_id"_q, OperationId());
	Request(
		context,
		"DELETE",
		ChatPath(chatId, u"/members/%1?"_q.arg(userId)
			+ query.toString(QUrl::FullyEncoded)),
		{},
		[=](QJsonObject) { answer.done(Updates()); });
}

void JoinChannel(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	const auto me = context.me;
	Request(context, "POST", ChatPath(chatId, u"/join"_q), {
		{ "operation_id", OperationId() },
	}, [=](QJsonObject chat) {
		if (const auto bridge = BridgeOf(context)) {
			bridge->applyCommunityChat(chat);
		}
		answer.done(MTP_messages_chatInviteJoinResultOk(Updates(
			{ MTP_updateChannel(MTP_long(qint64(Community::ChannelIdFromWireId(chatId).bare))) },
			{ Community::Channel(chat, me) })));
		Reapply(context, chatId);
	}, [](QString type) {
		// The server answers INVITE_HASH_EXPIRED for a chat with no public
		// name; ApiWrap::joinChannel shows nothing for it, but toasts "not
		// accessible" for CHANNEL_PRIVATE.
		return (type == u"INVITE_HASH_EXPIRED"_q)
			? u"CHANNEL_PRIVATE"_q
			: type;
	});
}

void LeaveChannel(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Request(context, "POST", ChatPath(chatId, u"/leave"_q), {
		{ "operation_id", OperationId() },
	}, [=](QJsonObject) {
		if (const auto bridge = BridgeOf(context)) {
			const auto chat = bridge->communityChat(chatId);
			if (!chat.isEmpty()) {
				bridge->applyCommunityChat(chat, false);
			}
		}
		answer.done(Updates());
	});
}

void DeleteChannel(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputChannel>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Request(context, "DELETE", ChatPath(chatId), {}, [=](QJsonObject) {
		answer.done(Updates());
	});
}

void FutureCreator(const Context &context, Reader &) {
	context.answer.fail(u"CHAT_OWNER_LEAVE"_q);
}

void ResolveUsername(const Context &context, Reader &reader) {
	const auto flags = reader.flags();
	const auto name = qs(reader.read<MTPstring>());
	if (flags & (1 << 0)) {
		[[maybe_unused]] const auto referer = reader.read<MTPstring>();
	}
	if (!reader.ok() || name.isEmpty()) {
		context.answer.fail(u"USERNAME_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	const auto path = u"/resolve/"_q
		+ QString::fromLatin1(QUrl::toPercentEncoding(name));
	Request(context, "GET", path, {}, [=](QJsonObject data) {
		const auto bridge = BridgeOf(context);
		if (!bridge) {
			answer.fail(u"USERNAME_NOT_OCCUPIED"_q);
			return;
		}
		const auto user = data.value("user").toObject();
		if (!user.isEmpty()) {
			bridge->ensureUser(user, false);
			answer.done(MTP_contacts_resolvedPeer(
				MTP_peerUser(MTP_long(user.value("id").toVariant().toLongLong())),
				MTP_vector<MTPChat>(),
				MTP_vector<MTPUser>()));
			return;
		}
		const auto chat = data.value("chat").toObject();
		const auto chatId = chat.value("id").toVariant().toLongLong();
		if (chatId == 0) {
			answer.fail(u"USERNAME_NOT_OCCUPIED"_q);
			return;
		}
		bridge->applyCommunityChat(chat, data.value("member").toBool());
		answer.done(MTP_contacts_resolvedPeer(
			MTP_peerChannel(MTP_long(qint64(Community::ChannelIdFromWireId(chatId).bare))),
			MTP_vector<MTPChat>(),
			MTP_vector<MTPUser>()));
	});
}

void ExportMessageLink(const Context &context, Reader &reader) {
	[[maybe_unused]] const auto flags = reader.flags();
	const auto rawCh = RawChannelId(reader.read<MTPInputChannel>());
	const auto id = reader.read<MTPint>().v;
	if (!reader.ok() || rawCh.bare == 0 || id <= 0) {
		context.answer.fail(u"MESSAGE_ID_INVALID"_q);
		return;
	}
	const auto chatId = Community::WireIdFromChannelId(rawCh);
	const auto bridge = BridgeOf(context);
	if (!bridge || !Community::IsChannelWireId(chatId)) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	if (Community::IsChannelDiscussionId(rawCh)
			&& Community::CommentIdFromDiscussionMsgId(MsgId(id)) > 0) {
		context.answer.fail(u"MESSAGE_ID_INVALID"_q);
		return;
	}
	if (bridge->hasCachedChannelPostSiteUrl(rawCh, MsgId(id))) {
		const auto url = bridge->channelPostSiteUrl(rawCh, MsgId(id));
		if (!url.isEmpty()) {
			context.answer.done(MTP_exportedMessageLink(
				MTP_string(url),
				MTP_string(QString())));
			return;
		}
	}
	const auto answer = context.answer;
	Request(context, "GET", ChatPath(chatId, u"/messages/%1"_q.arg(id)), {}, [=](QJsonObject data) {
		auto url = data.value("site_url").toString().trimmed();
		if (const auto b = BridgeOf(context)) {
			if (!url.isEmpty()) {
				b->cacheChannelPostSiteUrl(rawCh, MsgId(id), url);
			} else {
				url = b->channelPostSiteUrl(rawCh, MsgId(id));
			}
		}
		if (url.isEmpty()) {
			answer.fail(u"MESSAGE_ID_INVALID"_q);
			return;
		}
		answer.done(MTP_exportedMessageLink(
			MTP_string(url),
			MTP_string(QString())));
	});
}

void ExportChatInvite(const Context &context, Reader &reader) {
	[[maybe_unused]] const auto flags = reader.flags();
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"PEER_ID_INVALID"_q);
		return;
	}
	context.answer.fail(u"CHAT_ADMIN_REQUIRED"_q);
}

void NoInvites(const Context &context, Reader &) {
	context.answer.done(MTP_messages_exportedChatInvites(
		MTP_int(0),
		MTP_vector<MTPExportedChatInvite>(),
		MTP_vector<MTPUser>()));
}

void NoAdminsWithInvites(const Context &context, Reader &) {
	context.answer.done(MTP_messages_chatAdminsWithInvites(
		MTP_vector<MTPChatAdminWithInvites>(),
		MTP_vector<MTPUser>()));
}

void GetMessagesViews(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	const auto ids = reader.read<MTPVector<MTPint>>();
	const auto increment = mtpIsTrue(reader.read<MTPBool>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"PEER_ID_INVALID"_q);
		return;
	}
	auto list = QJsonArray();
	for (const auto &id : ids.v) {
		list.push_back(id.v);
	}
	const auto answer = context.answer;
	Request(context, "POST", ChatPath(chatId, u"/views"_q), {
		{ "ids", list },
		{ "increment", increment },
	}, [=](QJsonObject data) {
		auto counts = base::flat_map<int, int>();
		for (const auto &entry : data.value("views").toArray()) {
			const auto object = entry.toObject();
			counts[object.value("id").toInt()] = object.value("views").toInt();
		}
		auto views = QVector<MTPMessageViews>();
		views.reserve(ids.v.size());
		for (const auto &id : ids.v) {
			const auto i = counts.find(id.v);
			views.push_back(MTP_messageViews(
				MTP_flags(MTPDmessageViews::Flag::f_views),
				MTP_int((i != counts.end()) ? i->second : 0),
				MTPint(),
				MTPMessageReplies()));
		}
		answer.done(MTP_messages_messageViews(
			MTP_vector<MTPMessageViews>(views),
			MTP_vector<MTPChat>(),
			MTP_vector<MTPUser>()));
	});
}

void NoSendAs(const Context &context, Reader &) {
	context.answer.done(MTP_channels_sendAsPeers(
		MTP_vector<MTPSendAsPeer>(),
		MTP_vector<MTPChat>(),
		MTP_vector<MTPUser>()));
}

void NoSponsored(const Context &context, Reader &) {
	context.answer.done(MTP_messages_sponsoredMessagesEmpty());
}

void NoRecommendations(const Context &context, Reader &) {
	context.answer.done(MTP_messages_chats(MTP_vector<MTPChat>()));
}


void GetRichMessage(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	const auto id = reader.read<MTPint>().v;
	if (!reader.ok() || chatId == 0 || id <= 0) {
		context.answer.fail(u"MESSAGE_ID_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Request(context, "GET", ChatPath(chatId, u"/messages/%1"_q.arg(id)), {}, [=](QJsonObject data) {
		const auto bridge = BridgeOf(context);
		if (!bridge) {
			answer.fail(u"CHANNEL_INVALID"_q);
			return;
		}
		const auto peer = peerFromChannel(Community::ChannelIdFromWireId(chatId));
		const auto history = bridge->session().data().history(peer);
		auto messages = QVector<MTPMessage>();
		if (const auto prepared = bridge->prepareAnswerMessage(history, data)) {
			messages.push_back(*prepared);
		}
		answer.done(MTP_messages_messages(
			MTP_vector<MTPMessage>(messages),
			MTP_vector<MTPForumTopic>(),
			MTP_vector<MTPChat>(),
			MTP_vector<MTPUser>()));
	});
}

void GetDiscussionMessage(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	const auto postId = reader.read<MTPint>().v;
	if (!reader.ok() || chatId == 0 || postId <= 0) {
		context.answer.fail(u"MSG_ID_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Request(context, "GET", ChatPath(chatId, u"/posts/%1/discussion"_q.arg(postId)), {}, [=](QJsonObject data) {
		const auto bridge = BridgeOf(context);
		if (!bridge) {
			answer.fail(u"CHANNEL_INVALID"_q);
			return;
		}
		const auto discussionCh = Community::DiscussionChannelIdFromWireId(chatId);
		const auto discussionId = qint64(discussionCh.bare);
		const auto discussionHistory = bridge->session().data().history(peerFromChannel(discussionCh));
		auto post = data.value("post").toObject();
		post.insert("id", data.value("root_id"));
		post.insert("chat_id", discussionId);
		auto messages = QVector<MTPMessage>();
		if (const auto prepared = bridge->prepareAnswerMessage(discussionHistory, post)) {
			messages.push_back(*prepared);
		}
		using Flag = MTPDmessages_discussionMessage::Flag;
		const auto maxId = data.value("max_id").toInt();
		const auto readMaxId = data.value("read_max_id").toInt();
		auto flags = MTPDmessages_discussionMessage::Flags();
		if (maxId > 0) flags |= Flag::f_max_id;
		if (readMaxId > 0) flags |= Flag::f_read_inbox_max_id;
		auto chats = QVector<MTPChat>();
		if (const auto disc = bridge->communityChat(discussionId); !disc.isEmpty()) {
			chats.push_back(Community::Channel(disc, context.me, false));
		}
		answer.done(MTP_messages_discussionMessage(
			MTP_flags(flags),
			MTP_vector<MTPMessage>(messages),
			MTP_int(maxId),
			MTP_int(readMaxId),
			MTPint(),
			MTP_int(data.value("unread_count").toInt()),
			MTP_vector<MTPChat>(chats),
			MTP_vector<MTPUser>()));
	});
}

void GetReplies(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	const auto postId = reader.read<MTPint>().v;
	const auto offsetId = reader.read<MTPint>().v;
	[[maybe_unused]] const auto offsetDate = reader.read<MTPint>().v;
	const auto addOffset = reader.read<MTPint>().v;
	const auto limit = std::clamp(reader.read<MTPint>().v, 1, 100);
	if (!reader.ok() || chatId == 0 || postId <= 0) {
		context.answer.fail(u"MSG_ID_INVALID"_q);
		return;
	}
	auto path = ChatPath(chatId, u"/posts/%1/comments?limit=%2"_q.arg(postId).arg(limit));
	if (offsetId > 0) {
		if (addOffset < 0) {
			path += u"&around=%1"_q.arg(offsetId);
		} else {
			path += u"&before=%1"_q.arg(offsetId);
		}
	}
	const auto answer = context.answer;
	Request(context, "GET", path, {}, [=](QJsonObject data) {
		const auto bridge = BridgeOf(context);
		if (!bridge) {
			answer.fail(u"CHANNEL_INVALID"_q);
			return;
		}
		for (const auto &entry : data.value("users").toArray()) {
			bridge->ensureUser(entry.toObject(), false);
		}
		const auto discussionCh = Community::DiscussionChannelIdFromWireId(chatId);
		const auto discussionId = qint64(discussionCh.bare);
		const auto discussionHistory = bridge->session().data().history(peerFromChannel(discussionCh));
		auto messages = QVector<MTPMessage>();
		const auto items = data.value("items").toArray();
		for (auto i = items.size(); i > 0; --i) {
			auto item = items[i - 1].toObject();
			const auto commentId = item.value("id").toVariant().toLongLong();
			if (commentId > 0 && commentId <= INT32_MAX) {
				bridge->cacheDiscussionCommentPostId(
					discussionCh,
					MsgId(int32(commentId)),
					MsgId(postId));
			}
			item.insert("chat_id", discussionId);
			if (const auto prepared = bridge->prepareAnswerMessage(discussionHistory, item)) {
				messages.push_back(*prepared);
			}
		}
		answer.done(MTP_messages_channelMessages(
			MTP_flags(0),
			MTP_int(1),
			MTP_int(data.value("count").toInt()),
			MTPint(),
			MTP_vector<MTPMessage>(messages),
			MTP_vector<MTPForumTopic>(),
			MTP_vector<MTPChat>(),
			MTP_vector<MTPUser>()));
	});
}

void ReadDiscussion(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	const auto postId = reader.read<MTPint>().v;
	const auto readMaxId = reader.read<MTPint>().v;
	if (!reader.ok() || chatId == 0 || postId <= 0 || readMaxId <= 0) {
		context.answer.done(MTP_boolTrue());
		return;
	}
	const auto answer = context.answer;
	Request(
		context,
		"POST",
		ChatPath(chatId, u"/posts/%1/discussion/read"_q.arg(postId)),
		QJsonObject{ { "read_max_id", readMaxId } },
		[=](QJsonObject) { answer.done(MTP_boolTrue()); });
}


[[nodiscard]] QString WelcomePath(qint64 chatId, qint64 id = 0) {
	return ChatPath(chatId, id
		? u"/welcome-messages/%1"_q.arg(id)
		: u"/welcome-messages"_q);
}

void GetWelcomeMessages(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"PEER_ID_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Request(context, "GET", WelcomePath(chatId), {}, [=](QJsonObject data) {
		const auto bridge = BridgeOf(context);
		auto list = QVector<MTPEphemeralMessage>();
		for (const auto &entry : data.value("items").toArray()) {
			if (bridge) {
				list.push_back(bridge->welcomeMessage(entry.toObject(), true));
			}
		}
		answer.done(MTP_ephemeral_welcomeMessages(
			MTP_long(0),
			MTP_vector<MTPEphemeralMessage>(list)));
	});
}

[[nodiscard]] QJsonObject WelcomeBody(
		const Context &context,
		const QString &text,
		const MTPVector<MTPMessageEntity> &entities) {
	auto result = QJsonObject{ { "text", text } };
	if (const auto bridge = BridgeOf(context)) {
		result.insert("entities", bridge->entitiesJson(entities, text));
	}
	return result;
}

void SendWelcome(const Context &context, Reader &reader) {
	const auto flags = reader.flags();
	if (!(flags & (1 << 7)) || !(flags & (1 << 8)) || (flags & (1 << 2))) {
		context.answer.fail(u"MEDIA_INVALID"_q);
		return;
	}
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	[[maybe_unused]] const auto receiver = reader.read<MTPInputUser>();
	if (flags & (1 << 0)) {
		[[maybe_unused]] const auto queryId = reader.read<MTPlong>();
	}
	const auto text = qs(reader.read<MTPstring>());
	const auto entities = (flags & (1 << 1))
		? reader.read<MTPVector<MTPMessageEntity>>()
		: MTPVector<MTPMessageEntity>();
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"PEER_ID_INVALID"_q);
		return;
	}
	auto body = WelcomeBody(context, text, entities);
	body.insert("operation_id", OperationId());
	const auto answer = context.answer;
	Request(context, "POST", WelcomePath(chatId), body, [=](QJsonObject data) {
		const auto bridge = BridgeOf(context);
		if (!bridge) {
			answer.fail(u"PEER_ID_INVALID"_q);
			return;
		}
		answer.done(Updates({ MTP_updateNewEphemeralMessage(
			bridge->welcomeMessage(data, true)) }));
	});
}

void EditWelcome(const Context &context, Reader &reader) {
	const auto flags = reader.flags();
	if (!(flags & (1 << 6)) || !(flags & (1 << 7)) || (flags & (1 << 3))) {
		context.answer.fail(u"MEDIA_INVALID"_q);
		return;
	}
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	[[maybe_unused]] const auto receiver = reader.read<MTPInputUser>();
	const auto id = reader.read<MTPint>().v;
	const auto text = (flags & (1 << 0))
		? qs(reader.read<MTPstring>())
		: QString();
	const auto entities = (flags & (1 << 1))
		? reader.read<MTPVector<MTPMessageEntity>>()
		: MTPVector<MTPMessageEntity>();
	if (!reader.ok() || chatId == 0 || id <= 0) {
		context.answer.fail(u"MESSAGE_ID_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Request(
		context,
		"PATCH",
		WelcomePath(chatId, id),
		WelcomeBody(context, text, entities),
		[=](QJsonObject data) {
			const auto bridge = BridgeOf(context);
			if (!bridge) {
				answer.fail(u"PEER_ID_INVALID"_q);
				return;
			}
			answer.done(Updates({ MTP_updateEditEphemeralMessage(
				bridge->welcomeMessage(data, true)) }));
		});
}

void DeleteWelcome(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	const auto id = reader.read<MTPint>().v;
	if (!reader.ok() || chatId == 0 || id <= 0) {
		context.answer.fail(u"MESSAGE_ID_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Request(context, "DELETE", WelcomePath(chatId, id), {}, [=](QJsonObject) {
		answer.done(MTP_boolTrue());
	});
}

void DeleteAllWelcome(const Context &context, Reader &reader) {
	const auto chatId = ChatId(reader.read<MTPInputPeer>());
	if (!reader.ok() || chatId == 0) {
		context.answer.fail(u"PEER_ID_INVALID"_q);
		return;
	}
	const auto answer = context.answer;
	Request(context, "DELETE", WelcomePath(chatId), {}, [=](QJsonObject) {
		answer.done(MTP_boolTrue());
	});
}

using Handler = void(*)(const Context &, Reader &);

[[nodiscard]] Handler HandlerFor(mtpTypeId type) {
	switch (type) {
	case mtpc_channels_getFullChannel: return GetFullChannel;
	case mtpc_channels_getChannels: return GetChannels;
	case mtpc_channels_getParticipants: return GetParticipants;
	case mtpc_channels_getParticipant: return GetParticipant;
	case mtpc_channels_createChannel: return CreateChannel;
	case mtpc_channels_editTitle: return EditTitle;
	case mtpc_messages_editChatAbout: return EditAbout;
	case mtpc_channels_editPhoto: return EditPhoto;
	case mtpc_channels_togglePreHistoryHidden: return TogglePreHistoryHidden;
	case mtpc_channels_toggleSignatures: return ToggleSignatures;
	case mtpc_messages_setChatAvailableReactions: return SetAvailableReactions;
	case mtpc_channels_checkUsername: return CheckUsername;
	case mtpc_channels_updateUsername: return UpdateUsername;
	case mtpc_channels_deactivateAllUsernames: return DeactivateAllUsernames;
	case mtpc_channels_reorderUsernames: return AcceptUsernames;
	case mtpc_channels_toggleUsername: return AcceptUsernames;
	case mtpc_channels_inviteToChannel: return InviteToChannel;
	case mtpc_channels_editBanned: return EditBanned;
	case mtpc_channels_joinChannel: return JoinChannel;
	case mtpc_channels_leaveChannel: return LeaveChannel;
	case mtpc_channels_deleteChannel: return DeleteChannel;
	case mtpc_messages_getFutureChatCreatorAfterLeave: return FutureCreator;
	case mtpc_contacts_resolveUsername: return ResolveUsername;
	case mtpc_channels_exportMessageLink: return ExportMessageLink;
	case mtpc_messages_exportChatInvite: return ExportChatInvite;
	case mtpc_messages_getExportedChatInvites: return NoInvites;
	case mtpc_messages_getAdminsWithInvites: return NoAdminsWithInvites;
	case mtpc_channels_getSendAs: return NoSendAs;
	case mtpc_messages_getMessagesViews: return GetMessagesViews;
	case mtpc_messages_getSponsoredMessages: return NoSponsored;
	case mtpc_channels_getChannelRecommendations: return NoRecommendations;
	case mtpc_messages_getRichMessage: return GetRichMessage;
	case mtpc_messages_getDiscussionMessage: return GetDiscussionMessage;
	case mtpc_messages_getReplies: return GetReplies;
	case mtpc_messages_readDiscussion: return ReadDiscussion;
	case mtpc_ephemeral_getWelcomeMessages: return GetWelcomeMessages;
	case mtpc_ephemeral_sendMessage: return SendWelcome;
	case mtpc_ephemeral_editMessage: return EditWelcome;
	case mtpc_ephemeral_deleteWelcomeMessage: return DeleteWelcome;
	case mtpc_ephemeral_deleteAllWelcomeMessages: return DeleteAllWelcome;
	}
	return nullptr;
}

} // namespace

bool Intercepts(const SerializedRequest &request) {
	return HandlerFor(Mtp::RequestType(request)) != nullptr;
}

void Intercept(
		not_null<MTP::Instance*> instance,
		mtpRequestId requestId,
		const SerializedRequest &request) {
	const auto handler = HandlerFor(Mtp::RequestType(request));
	const auto session = Mtp::SessionFor(instance);
	auto context = Context{
		.session = base::make_weak(session),
		.client = session ? &ClientFor(session) : nullptr,
		.answer = Answer(instance, requestId),
	};
	if (!handler || !context.client) {
		context.answer.fail(u"CHANNEL_INVALID"_q);
		return;
	}
	context.me = context.client->meId();
	auto reader = Reader(request);
	handler(context, reader);
}

}
