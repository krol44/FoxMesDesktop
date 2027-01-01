/*
This file is part of FoxMes Desktop.
*/
#pragma once

#include "data/data_peer_id.h"
#include "mtproto/core_types.h"

#include <QtCore/QJsonObject>
#include <QtCore/QString>

namespace Main {
class Session;
}

namespace CustomBackend::Community {

inline constexpr uint64_t kChannelPeerBit = uint64_t(1) << 41;
inline constexpr uint64_t kChannelDiscussionBit = uint64_t(1) << 42;
inline constexpr uint64_t kChannelIdMask = (uint64_t(1) << 40) - 1;

[[nodiscard]] inline bool IsChannelWireId(qint64 wireId) {
	return wireId < 0;
}

[[nodiscard]] inline ChannelId ChannelIdFromWireId(qint64 wireId) {
	if (wireId < 0) {
		return ChannelId(kChannelPeerBit | (uint64_t(-wireId) & kChannelIdMask));
	}
	return ChannelId(uint64_t(wireId));
}

[[nodiscard]] inline ChannelId DiscussionChannelIdFromWireId(qint64 wireId) {
	if (wireId < 0) {
		return ChannelId(kChannelDiscussionBit | (uint64_t(-wireId) & kChannelIdMask));
	}
	return ChannelId(kChannelDiscussionBit | (uint64_t(wireId) & kChannelIdMask));
}

[[nodiscard]] inline bool IsChannelDiscussionId(ChannelId id) {
	return (id.bare & kChannelDiscussionBit) != 0;
}

[[nodiscard]] inline bool IsTaggedChannelId(ChannelId id) {
	return (id.bare & kChannelPeerBit) != 0;
}

[[nodiscard]] inline qint64 WireIdFromChannelId(ChannelId id) {
	if (id.bare == 0) {
		return 0;
	}
	if ((id.bare & kChannelPeerBit) != 0) {
		return -qint64(id.bare & kChannelIdMask);
	}
	if ((id.bare & kChannelDiscussionBit) != 0) {
		return -qint64(id.bare & kChannelIdMask);
	}
	return qint64(id.bare);
}

[[nodiscard]] inline qint64 ParentWireIdFromDiscussion(ChannelId id) {
	return IsChannelDiscussionId(id) ? WireIdFromChannelId(id) : 0;
}

inline constexpr qint64 kChannelMsgSlotStride = 16;
inline constexpr qint64 kDiscussionCommentBase = qint64(1) << 30;

[[nodiscard]] inline qint64 ChannelTopicIdFromMsgId(MsgId msgId) {
	return (msgId.bare >= kChannelMsgSlotStride)
		? (msgId.bare / kChannelMsgSlotStride)
		: msgId.bare;
}

[[nodiscard]] inline MsgId ChannelMsgIdFromTopicId(qint64 topicId) {
	return (topicId > 0 && topicId <= (INT32_MAX / kChannelMsgSlotStride))
		? MsgId(int32(topicId * kChannelMsgSlotStride))
		: MsgId();
}

[[nodiscard]] inline qint64 CommentIdFromDiscussionMsgId(MsgId msgId) {
	return (msgId.bare > kDiscussionCommentBase)
		? (msgId.bare - kDiscussionCommentBase)
		: 0;
}

[[nodiscard]] inline MsgId DiscussionMsgIdFromCommentId(qint64 commentId) {
	return (commentId > 0 && commentId <= (INT32_MAX - kDiscussionCommentBase))
		? MsgId(int32(kDiscussionCommentBase + commentId))
		: MsgId();
}

[[nodiscard]] inline PeerId ResolveDiscussionShowPeer(PeerId peerId) {
	if (peerIsChannel(peerId)) {
		const auto ch = peerToChannel(peerId);
		if (IsChannelDiscussionId(ch)) {
			return peerFromChannel(ChannelIdFromWireId(WireIdFromChannelId(ch)));
		}
	}
	return peerId;
}

[[nodiscard]] bool IsCommunity(const QJsonObject &chat);
[[nodiscard]] bool IsChannel(const QJsonObject &chat);
[[nodiscard]] qint64 OwnerId(const QJsonObject &chat);

[[nodiscard]] MTPChat Channel(
	const QJsonObject &chat,
	qint64 me,
	bool member = true);

[[nodiscard]] MTPChatFull ChannelFull(
	not_null<Main::Session*> session,
	const QJsonObject &chat,
	qint64 me,
	const MTPPeerNotifySettings &notify,
	TimeId ttlPeriod);

[[nodiscard]] MTPChannelParticipant Participant(
	const QJsonObject &member,
	qint64 me);

[[nodiscard]] MTPChatAdminRights OwnerRights();

[[nodiscard]] MTPMessageAction Action(
	not_null<Main::Session*> session,
	const QJsonObject &action,
	qint64 actorId,
	bool channel);

}
