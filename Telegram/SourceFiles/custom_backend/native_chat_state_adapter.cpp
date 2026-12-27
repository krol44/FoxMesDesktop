#include "custom_backend/native_chat_state_adapter.h"

#include "base/unixtime.h"
#include "custom_backend/api_client.h"
#include "custom_backend/native_bridge.h"
#include "custom_backend/native_mtp_router.h"
#include "custom_backend/native_runtime.h"
#include "custom_backend/native_topic_channels.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/view/history_view_element.h"
#include "data/data_channel.h"
#include "data/data_history_messages.h"
#include "data/data_session.h"
#include "custom_backend/saved_reminder_state.h"
#include "data/data_peer.h"
#include "main/main_session.h"
#include "mtproto/details/mtproto_serialized_request.h"

#include <QtCore/QJsonObject>
#include <QtCore/QUuid>

namespace CustomBackend {

void ReadHistory(
        not_null<History*> history,
        MsgId tillId,
        std::function<void()> done) {
    const auto bridge = Enabled()
        ? BridgeFor(&history->session())
        : nullptr;
    if (!bridge) {
        if (done) done();
        return;
    }
    bridge->readHistory(history, tillId.bare, std::move(done));
}

void SetChatUnreadMark(not_null<History*> history, bool unread) {
    const auto bridge = Enabled()
        ? BridgeFor(&history->session())
        : nullptr;
    if (!bridge) {
        return;
    }
    bridge->setChatUnreadMark(history, unread);
}

std::optional<int> CountUnreadSavedReminders(
        not_null<const History*> history, MsgId readTillId) {
    if (!history->folderKnown()) return std::nullopt;
    if (history->isEmpty()) {
        const auto messages = const_cast<History*>(history.get())->maybeMessages();
        if (!messages) return std::nullopt;
        return messages->countAfter(readTillId, 10000, [&](MsgId id) {
            const auto item = history->owner().message(history->peer->id, id);
            return item && item->isRegular() && item->isFromScheduled();
        });
    }
    auto messages = std::vector<SavedReminderMessage>();
    for (const auto &block : history->blocks) {
        for (const auto &view : block->messages) {
            const auto item = view->data();
            if (item->isRegular()) messages.push_back({ item->id.bare, item->isFromScheduled() });
        }
    }
    return CountSavedReminders(messages,
        history->inboxReadTillId().bare + 1, readTillId.bare,
        history->minMsgId().bare, history->maxMsgId().bare,
        history->unreadCountKnown() ? std::optional<int>(history->unreadCount()) : std::nullopt,
        history->loadedAtTop(), history->loadedAtBottom());
}

HistoryView::Element *FirstUnreadSavedReminder(not_null<History*> history) {
    for (const auto &block : history->blocks) {
        for (const auto &view : block->messages) {
            const auto item = view->data();
            if (item->isRegular() && IsUnreadSavedReminder(item)) return view.get();
        }
    }
    return nullptr;
}

bool IsUnreadSavedReminder(not_null<const HistoryItem*> item) {
    return item->isFromScheduled() && item->id > item->history()->inboxReadTillId();
}

bool ShouldBeInChatList(not_null<const History*> history) {
    const auto bridge = BridgeFor(&history->session());
    return bridge
        && history->folderKnown()
        && !history->peer->migrateTo()
        && bridge->hasChat(history->peer->id);
}

namespace ChatState {

bool Intercepts(const MTP::details::SerializedRequest &request) {
    return Mtp::RequestType(request) == mtpc_messages_setHistoryTTL;
}

void Intercept(
        not_null<MTP::Instance*> instance,
        mtpRequestId requestId,
        const MTP::details::SerializedRequest &request) {
    const auto answer = Mtp::Answer(instance, requestId);
    auto reader = Mtp::Reader(request);
    const auto inputPeer = reader.read<MTPInputPeer>();
    const auto period = TimeId(reader.read<MTPint>().v);
    const auto session = Mtp::SessionFor(instance);
    if (!reader.ok() || !session) {
        answer.fail(u"PEER_ID_INVALID"_q);
        return;
    }
    crl::on_main(session, [=] {
        const auto bridge = BridgeFor(session);
        const auto peer = Data::PeerFromInputMTP(&session->data(), inputPeer);
        if (!bridge || !peer) {
            answer.fail(u"PEER_ID_INVALID"_q);
            return;
        }
        if (peer->isSelf() || TopicChannels::IsTopicChannelPeer(peer)) {
            answer.fail(u"TTL_NOT_ALLOWED"_q, 400);
            return;
        }
        const auto peerId = peer->id;
        const auto weak = base::make_weak(session);
        const auto sendForChat = [=](qint64 chatId) {
            const auto strong = weak.get();
            if (!strong || chatId <= 0) {
                answer.fail(u"CHAT_ID_INVALID"_q, 404);
                return;
            }
            ClientFor(strong).setChatHistoryTTL(
                chatId,
                int(period),
                QUuid::createUuid().toString(QUuid::WithoutBraces),
                [=](QJsonDocument doc, QString error, int status) {
                    if (!error.isEmpty() || !doc.isObject()) {
                        answer.fail(
                            Mtp::ErrorType(
                                doc,
                                error,
                                status,
                                u"CHAT_ID_INVALID"_q,
                                u"CHAT_ADMIN_REQUIRED"_q),
                            status > 0 ? status : 400);
                        return;
                    }
                    const auto root = doc.object();
                    const auto appliedTtl = TimeId(
                        std::max(0, root.value("ttl_period").toInt()));
                    if (const auto s = weak.get()) {
                        if (const auto b = BridgeFor(s)) {
                            if (const auto p = s->data().peerLoaded(peerId)) {
                                b->applyChatHistoryTtlResult(
                                    chatId,
                                    p,
                                    appliedTtl,
                                    root.value("message").toObject());
                            }
                        }
                    }
                    const auto flags = appliedTtl
                        ? MTPDupdatePeerHistoryTTL::Flag::f_ttl_period
                        : MTPDupdatePeerHistoryTTL::Flags();
                    answer.done(MTP_updates(
                        MTP_vector<MTPUpdate>(1, MTP_updatePeerHistoryTTL(
                            MTP_flags(flags),
                            peerToMTP(peerId),
                            appliedTtl ? MTP_int(appliedTtl) : MTPint())),
                        MTP_vector<MTPUser>(),
                        MTP_vector<MTPChat>(),
                        MTP_int(base::unixtime::now()),
                        MTP_int(0)));
                });
        };
        const auto history = session->data().history(peer);
        if (const auto known = bridge->chatIdFor(history); known > 0) {
            sendForChat(known);
        } else if (const auto channel = peer->asChannel()) {
            sendForChat(qint64(peerToChannel(channel->id).bare));
        } else {
            bridge->resolveChatId(history, sendForChat);
        }
    });
}

}

}
