#include "custom_backend/native_reactions_adapter.h"

#include "base/flat_map.h"
#include "base/unixtime.h"
#include "custom_backend/native_bridge.h"
#include "custom_backend/api_client.h"
#include "custom_backend/default_reaction_state.h"
#include "mtproto/mtp_instance.h"
#include <QUuid>
#include "custom_backend/native_runtime.h"
#include "history/history_item.h"
#include "data/data_message_reactions.h"
#include "data/data_message_reaction_id.h"
#include "data/data_peer_id.h"
#include "data/data_document.h"
#include "data/data_session.h"
#include "data/stickers/data_custom_emoji.h"
#include "ui/emoji_config.h"
#include "ui/text/text_utilities.h"
#include "main/main_session.h"

#include <QHash>
#include <QPointer>
#include <QSet>

namespace CustomBackend::Reactions {
namespace {

struct State final {
    Data::Reactions *reactions = nullptr;
    DefaultReactionState favorite;
    std::vector<Mtp::Answer> favoriteAnswers;
    bool favoriteLoading = false;
    std::vector<CatalogItem> catalog;
    std::vector<CatalogItem> channelCatalog;
    int maxSelected = 3;

    std::vector<DocumentId> topUsage;
    std::vector<DocumentId> recentUsage;

    base::flat_map<DocumentId, QString> emojiByDocumentId;
    base::flat_map<DocumentId, QString> standardEmojiById;
    base::flat_map<QString, DocumentId> standardIdByBare;
    rpl::event_stream<> catalogChanged;
};

[[nodiscard]] QString BareEmoji(QString value) {
    return value.remove(QChar(0xFE0F)).trimmed();
}

[[nodiscard]] QString CanonicalStandardEmoji(const QString &value) {
    if (const auto emoji = Ui::Emoji::Find(value)) {
        return emoji->id();
    }
    const auto bare = BareEmoji(value);
    if (const auto emoji = Ui::Emoji::Find(bare)) {
        return emoji->id();
    }
    return value.trimmed();
}

void RememberStandardMapping(State &state, DocumentId id, const QString &emoji) {
    if (!id || emoji.isEmpty()) {
        return;
    }
    const auto canonical = CanonicalStandardEmoji(emoji);
    const auto bare = BareEmoji(canonical);
    if (canonical.isEmpty() || bare.isEmpty()) {
        return;
    }
    state.standardEmojiById[id] = canonical;
    state.standardIdByBare.emplace(bare, id);
    state.emojiByDocumentId[id] = canonical;
}

base::flat_map<not_null<Main::Session*>, std::unique_ptr<State>> &States() {
    static auto value = base::flat_map<
        not_null<Main::Session*>,
        std::unique_ptr<State>>();
    return value;
}

[[nodiscard]] State &StateFor(not_null<Main::Session*> session) {
    auto &slot = States()[session];
    if (!slot) {
        slot = std::make_unique<State>();
    }
    return *slot;
}

[[nodiscard]] State *FindState(Main::Session *session) {
    const auto i = session ? States().find(session) : States().end();
    return (i == States().end()) ? nullptr : i->second.get();
}

void DispatchFavorite(not_null<Main::Session*> session);

[[nodiscard]] DocumentId EffectiveFavorite(const State &state) {
    auto catalog = std::vector<DefaultReactionState::Entry>();
    for (const auto &entry : state.catalog) catalog.push_back({ entry.id, entry.emoji.toStdString() });
    return state.favorite.effective(catalog);
}

void DispatchFavorite(not_null<Main::Session*> session) {
    auto &state = StateFor(session);
    if (state.favorite.sent || !state.favorite.desired) return;
    if (state.favorite.revision < 0) { RequestFavorite(session); return; }
    const auto mutation = *state.favorite.begin();
    const auto sent = mutation.id;
    auto answers = std::move(state.favoriteAnswers);
    state.favoriteAnswers.clear();
    if (mutation.unchanged) {
        state.favorite.finish(true);
        for (const auto &answer : answers) answer.done(MTP_boolTrue());
        ApplyFavorite(session);
        return;
    }
    const auto body = QJsonObject{
        {"emoji_id", qint64(sent)},
        {"expected_revision", qint64(mutation.revision)},
        {"operation_id", QUuid::createUuid().toString(QUuid::WithoutBraces)},
    };
    const auto weak = base::make_weak(session);
    const auto finish = [weak, answers = std::move(answers)](QJsonDocument doc, QString error, int status) {
        const auto session = weak.get();
        const auto state = FindState(session);
        if (!state) return;
        const auto success = error.isEmpty() && status == 200 && doc.object().contains("revision");
        state->favorite.finish(success);
        if (success) ReceiveFavorite(session, doc.object());
        else if (status == 409 && doc.object().value("state").isObject()) ReceiveFavorite(session, doc.object().value("state").toObject());
        ApplyFavorite(session);
        for (const auto &answer : answers) {
            if (success) answer.done(MTP_boolTrue());
            else answer.fail(u"REACTION_INVALID"_q);
        }
        if (!success) {
            state->favorite.desired.reset();
            for (const auto &answer : state->favoriteAnswers) answer.fail(u"REACTION_INVALID"_q);
            state->favoriteAnswers.clear();
            ApplyFavorite(session);
        } else if (state->favorite.desired) DispatchFavorite(session);
        if (!success) RequestFavorite(session);
    };
    ClientFor(session).communityRequest("PUT", u"/reactions/default"_q, body,
        [weak, body, finish](QJsonDocument doc, QString error, int status) {
            if (!weak) return;
            if (status <= 0 || status >= 500) {
                ClientFor(weak.get()).operationResult(body.value("operation_id").toString(),
                    [finish](QJsonDocument recovered, QString lookupError, int lookupStatus) {
                        const auto value = recovered.object();
                        if (lookupError.isEmpty() && value.value("status").toString() == u"done"_q && value.value("result").isObject()) {
                            finish(QJsonDocument(value.value("result").toObject()), {}, 200);
                        } else finish({}, u"NETWORK_ERROR"_q, lookupStatus == 409 ? 409 : 500);
                    });
            } else finish(doc, error, status);
        });
}

struct Aggregate final {
    int count = 0;
    bool chosen = false;
    QString standardEmoji;
    QVector<qint64> recentUserIds;
    QVector<qint64> unreadUserIds;
};

QVector<MTPReactionCount> BuildCounts(
        Main::Session *session,
        const QHash<DocumentId, Aggregate> &aggregates,
        const QVector<DocumentId> &order) {
    auto result = QVector<MTPReactionCount>();
    auto chosenOrder = 0;
    for (const auto emojiId : order) {
        const auto i = aggregates.find(emojiId);
        if (i == aggregates.end() || !emojiId || i->count <= 0) {
            continue;
        }
        using Flag = MTPDreactionCount::Flag;
        const auto flags = i->chosen ? Flag::f_chosen_order : Flag();
        result.push_back(MTP_reactionCount(
            MTP_flags(flags),
            i->chosen ? MTP_int(++chosenOrder) : MTPint(),
            Data::ReactionToMTP(ReactionIdFor(session, emojiId, i->standardEmoji)),
            MTP_int(i->count)));
    }
    return result;
}

QVector<MTPMessagePeerReaction> BuildRecent(
        Main::Session *session,
        const QHash<DocumentId, Aggregate> &aggregates,
        const QVector<DocumentId> &order,
        qint64 myUserId) {
    auto result = QVector<MTPMessagePeerReaction>();
    const auto now = base::unixtime::now();
    for (const auto emojiId : order) {
        const auto i = aggregates.find(emojiId);
        if (i == aggregates.end() || !emojiId) {
            continue;
        }
        auto seen = QSet<qint64>();
        for (const auto userId : i->recentUserIds) {
            if (userId <= 0 || seen.contains(userId)) {
                continue;
            }
            seen.insert(userId);
            using Flag = MTPDmessagePeerReaction::Flag;
            using Flags = base::flags<Flag>;
            auto flags = Flags();
            if (userId == myUserId) {
                flags |= Flag::f_my;
            }
            const auto unread = ranges::any_of(i->unreadUserIds, [=](qint64 id) {
                return id == userId;
            });
            if (unread && userId != myUserId) {
                flags |= Flag::f_unread;
            }
            result.push_back(MTP_messagePeerReaction(
                MTP_flags(flags),
                peerToMTP(peerFromUser(UserId(userId))),
                MTP_int(now),
                Data::ReactionToMTP(ReactionIdFor(session, emojiId, i->standardEmoji))));
        }
    }
    return result;
}

QPair<QHash<DocumentId, Aggregate>, QVector<DocumentId>> Normalize(
        Main::Session *session,
        const QJsonArray &reactions,
        qint64 myUserId) {
    auto aggregates = QHash<DocumentId, Aggregate>();
    auto order = QVector<DocumentId>();
    for (const auto &entry : reactions) {
        const auto object = entry.toObject();
        const auto emojiId = DocumentId(
            object.value("emoji_id").toVariant().toLongLong());
        if (!emojiId) {
            continue;
        }
        if (!aggregates.contains(emojiId)) {
            order.push_back(emojiId);
        }
        auto &aggregate = aggregates[emojiId];
        if (object.value("standard").toBool()) {
            const auto emoji = object.value("emoji").toString();
            if (!emoji.isEmpty()) {
                aggregate.standardEmoji = emoji;
                if (session) {
                    RememberStandardMapping(StateFor(session), emojiId, emoji);
                }
            }
        }
        const auto explicitCount = object.value("count").toInt();
        aggregate.count += (explicitCount > 0) ? explicitCount : 1;
        aggregate.chosen = aggregate.chosen
            || object.value("chosen").toBool()
            || (object.value("user_id").toVariant().toLongLong() == myUserId);
        const auto recent = object.value("recent_user_ids").toArray();
        for (const auto &user : recent) {
            const auto userId = user.toVariant().toLongLong();
            if (userId > 0) {
                aggregate.recentUserIds.push_back(userId);
            }
        }
        const auto legacyUserId = object.value("user_id").toVariant().toLongLong();
        if (legacyUserId > 0) {
            aggregate.recentUserIds.push_back(legacyUserId);
            if (object.value("unread").toBool()) {
                aggregate.unreadUserIds.push_back(legacyUserId);
            }
        }
    }
    return { aggregates, order };
}

} // namespace

MTPMessageReactions Build(
        Main::Session *session,
        const QJsonArray &reactions,
        qint64 myUserId) {
    const auto normalized = Normalize(session, reactions, myUserId);
    const auto counts = BuildCounts(session, normalized.first, normalized.second);
    const auto recent = BuildRecent(session, normalized.first, normalized.second, myUserId);
    using Flag = MTPDmessageReactions::Flag;
    using Flags = base::flags<Flag>;
    const auto anonymous = ranges::any_of(reactions, [](const QJsonValue &v) {
        const auto object = v.toObject();
        return (object.value("count").toInt() > 0)
            && !object.value("user_id").toVariant().toLongLong();
    });
    auto flags = anonymous ? Flags() : Flags(Flag::f_can_see_list);
    if (!recent.isEmpty()) {
        flags |= Flag::f_recent_reactions;
    }
    return MTP_messageReactions(
        MTP_flags(flags),
        MTP_vector<MTPReactionCount>(counts),
        recent.isEmpty()
            ? MTPVector<MTPMessagePeerReaction>()
            : MTP_vector<MTPMessagePeerReaction>(recent),
        MTPVector<MTPMessageReactor>());
}

void RegisterStandardEmojis(
        not_null<Main::Session*> session,
        const std::vector<std::pair<DocumentId, QString>> &items) {
    auto &state = StateFor(session);
    for (const auto &[id, emoji] : items) {
        RememberStandardMapping(state, id, emoji);
    }
}

Data::ReactionId ReactionIdFor(
        Main::Session *session,
        DocumentId emojiId,
        const QString &standardEmoji) {
    if (!emojiId) {
        return Data::ReactionId();
    }
    if (!standardEmoji.isEmpty()) {
        return Data::ReactionId{ CanonicalStandardEmoji(standardEmoji) };
    }
    if (const auto state = FindState(session)) {
        if (const auto i = state->standardEmojiById.find(emojiId)
            ; i != state->standardEmojiById.end()) {
            return Data::ReactionId{ i->second };
        }
    }
    return Data::ReactionId{ emojiId };
}

DocumentId CatalogIdFor(
        Main::Session *session,
        const Data::ReactionId &id) {
    if (const auto customId = id.custom()) {
        return customId;
    }
    const auto emoji = id.emoji();
    if (emoji.isEmpty()) {
        return 0;
    }
    const auto state = FindState(session);
    if (!state) {
        return 0;
    }
    const auto bare = BareEmoji(emoji);
    if (const auto i = state->standardIdByBare.find(bare)
        ; i != state->standardIdByBare.end()) {
        return i->second;
    }
    return 0;
}

DocumentId CatalogIdFor(
        Main::Session *session,
        const MTPReaction &reaction) {
    if (reaction.type() == mtpc_reactionCustomEmoji) {
        return DocumentId(reaction.c_reactionCustomEmoji().vdocument_id().v);
    } else if (reaction.type() == mtpc_reactionEmoji) {
        return CatalogIdFor(
            session,
            Data::ReactionId{ qs(reaction.c_reactionEmoji().vemoticon()) });
    }
    return 0;
}

DocumentId ChannelCatalogIdFor(
        Main::Session *session,
        const MTPReaction &reaction) {
    if (reaction.type() == mtpc_reactionCustomEmoji) {
        const auto id = DocumentId(reaction.c_reactionCustomEmoji().vdocument_id().v);
        return (id > 0 && id < DocumentId(1000000)) ? id : 0;
    } else if (reaction.type() == mtpc_reactionEmoji) {
        const auto state = FindState(session);
        if (!state) {
            return 0;
        }
        const auto bare = BareEmoji(qs(reaction.c_reactionEmoji().vemoticon()));
        if (bare.isEmpty()) {
            return 0;
        }
        for (const auto &entry : state->channelCatalog) {
            if (entry.id > 0 && entry.id < DocumentId(1000000) && BareEmoji(entry.emoji) == bare) {
                return entry.id;
            }
        }
    }
    return 0;
}

MTPReaction ToMTP(Main::Session *session, DocumentId emojiId) {
    return Data::ReactionToMTP(ReactionIdFor(session, emojiId));
}

void SetAvailableCatalog(
        not_null<Main::Session*> session,
        const std::vector<CatalogItem> &items) {
    auto entries = std::vector<CatalogItem>();
    entries.reserve(items.size());
    for (const auto &item : items) {
        if (!item.id || item.emoji.isEmpty()) {
            continue;
        }
        entries.push_back(item);
    }
    auto &state = StateFor(session);
    for (const auto &entry : entries) {
        state.emojiByDocumentId[entry.id] = entry.emoji;
        if (entry.standard) {
            RememberStandardMapping(state, entry.id, entry.emoji);
        }
    }
    state.catalog = std::move(entries);
    state.catalogChanged.fire({});
    ApplyFavorite(session);
}

void SetUsageLists(
        not_null<Main::Session*> session,
        const std::vector<DocumentId> &top,
        const std::vector<DocumentId> &recent) {
    auto &state = StateFor(session);
    state.topUsage = top;
    state.recentUsage = recent;
}

int MaxSelectedReactions(not_null<Main::Session*> session) {
    return StateFor(session).maxSelected;
}

void SetMaxSelectedReactions(not_null<Main::Session*> session, int value) {
    if (value < 1) {
        return;
    }
    StateFor(session).maxSelected = value;
}

std::vector<Data::Reaction> BuildAvailableReactions(
		not_null<Main::Session*> session) {
	auto &state = StateFor(session);
	auto effectsByBare = base::flat_map<QString, DocumentData*>();
	for (const auto &[emoji, effectDoc] : StickerSets::ReactionEffectsByEmoji(session)) {
		const auto bare = BareEmoji(emoji);
		if (!bare.isEmpty()) {
			effectsByBare.emplace(bare, effectDoc.get());
		}
	}
	auto result = std::vector<Data::Reaction>();
	result.reserve(state.catalog.size());
	for (const auto &entry : state.catalog) {
		if (entry.emoji.isEmpty() || entry.url.isEmpty()) {
			continue;
		}
		const auto icon = StickerSets::Register(session, entry);
		if (entry.standard) {
			const auto canonical = CanonicalStandardEmoji(entry.emoji);
			const auto bare = BareEmoji(canonical);
			const auto effIt = effectsByBare.find(bare);
			const auto appear = entry.appearAnimation
				? StickerSets::RegisterReactionSlot(
					session,
					*entry.appearAnimation,
					StickerSets::ReactionSlot::Appear)
				: icon;
			const auto select = entry.selectAnimation
				? StickerSets::RegisterReactionSlot(
					session,
					*entry.selectAnimation,
					StickerSets::ReactionSlot::Select)
				: icon;
			const auto center = entry.centerIcon
				? StickerSets::RegisterReactionSlot(
					session,
					*entry.centerIcon,
					StickerSets::ReactionSlot::Center).get()
				: nullptr;
			const auto around = entry.aroundAnimation
				? StickerSets::RegisterReactionSlot(
					session,
					*entry.aroundAnimation,
					StickerSets::ReactionSlot::Around).get()
				: ((effIt != effectsByBare.end()) ? effIt->second : nullptr);
			result.push_back(Data::Reaction{
				.id = Data::ReactionId{ canonical },
				.title = canonical,
				.appearAnimation = appear,
				.selectAnimation = select,
				.centerIcon = center,
				.aroundAnimation = around,
				.active = true,
			});
		} else {
			result.push_back(Data::Reaction{
				.id = Data::ReactionId{ entry.id },
				.title = entry.emoji,
				.appearAnimation = icon,
				.selectAnimation = icon,
				.active = true,
			});
		}
	}
	return result;
}

void ApplyDefault(
		not_null<Main::Session*> session,
		not_null<Data::Reactions*> reactions) {
	if (reactions->_defaultRequestId) {
		return;
	}
	reactions->_defaultRequestId = 1;

	crl::on_main(session.get(), [=] {
		auto &self = *reactions;
		self._defaultRequestId = 0;
		self._defaultHash = 0;

		const auto oldCache = base::take(self._iconsCache);
		const auto toCache = [&](DocumentData *document) {
			if (document) {
				self._iconsCache.emplace(document, document->createMediaView());
			}
		};
		const auto list = BuildAvailableReactions(session);
		self._active.clear();
		self._available.clear();
		self._active.reserve(list.size());
		self._available.reserve(list.size());
		auto availableIds = base::flat_set<Data::ReactionId>();
		for (const auto &reaction : list) {
			availableIds.emplace(reaction.id);
			self._available.push_back(reaction);
			self._active.push_back(reaction);
			toCache(reaction.appearAnimation);
			toCache(reaction.selectAnimation);
			toCache(reaction.centerIcon);
			toCache(reaction.aroundAnimation);
		}
		auto effectsByBare = base::flat_map<QString, not_null<DocumentData*>>();
		for (const auto &[emoji, effectDoc] : StickerSets::ReactionEffectsByEmoji(session)) {
			const auto bare = BareEmoji(emoji);
			if (!bare.isEmpty()) {
				effectsByBare.emplace(bare, effectDoc);
			}
			toCache(effectDoc);
		}
		for (const auto &[emoji, animDoc] : StickerSets::AnimatedEmojiDocuments(session)) {
			const auto canonical = CanonicalStandardEmoji(emoji);
			const auto rid = Data::ReactionId{ canonical };
			if (canonical.isEmpty() || !availableIds.emplace(rid).second) {
				continue;
			}
			const auto bare = BareEmoji(canonical);
			const auto effIt = effectsByBare.find(bare);
			self._available.push_back(Data::Reaction{
				.id = rid,
				.title = canonical,
				.appearAnimation = animDoc,
				.selectAnimation = animDoc,
				.aroundAnimation = (effIt != effectsByBare.end())
					? effIt->second.get()
					: nullptr,
				.active = false,
			});
		}
		for (const auto &[bare, effectDoc] : effectsByBare) {
			const auto addEffectVariant = [&](const QString &key) {
				if (key.isEmpty()) {
					return;
				}
				const auto rid = Data::ReactionId{ key };
				if (!availableIds.emplace(rid).second) {
					return;
				}
				self._available.push_back(Data::Reaction{
					.id = rid,
					.title = key,
					.appearAnimation = effectDoc,
					.selectAnimation = effectDoc,
					.aroundAnimation = effectDoc.get(),
					.active = false,
				});
			};
			addEffectVariant(bare);
			addEffectVariant(bare + QChar(0xFE0F));
		}
		const auto resolveUsage = [&](
				const std::vector<DocumentId> &usage,
				std::vector<Data::ReactionId> &ids,
				std::vector<Data::Reaction> &into) {
			ids.clear();
			into.clear();
			ids.reserve(usage.size());
			into.reserve(usage.size());
			for (const auto emojiId : usage) {
				const auto wanted = ReactionIdFor(session, emojiId);
				for (const auto &reaction : list) {
					if (reaction.id == wanted) {
						ids.push_back(reaction.id);
						into.push_back(reaction);
						break;
					}
				}
			}
		};
		const auto &state = StateFor(session);
		ApplyFavorite(session);
		resolveUsage(state.topUsage, self._topIds, self._top);
		resolveUsage(state.recentUsage, self._recentIds, self._recent);
		if (self._waitingForReactions) {
			self._waitingForReactions = false;
			self.resolveReactionImages();
		}
		if (self._genericAnimations.empty()) {
			self.requestGeneric();
		}
		self.refreshEffects();
		self._defaultUpdated.fire({});
		self._topUpdated.fire({});
		self._recentUpdated.fire({});
	});
}

void ApplyFavorite(not_null<Main::Session*> session) {
    const auto state = FindState(session);
    if (!state || !state->reactions) return;
    auto &reactions = *state->reactions;
    const auto id = EffectiveFavorite(*state);
    reactions.applyFavorite(id ? ReactionIdFor(session, id) : Data::ReactionId());
    reactions._favorite = reactions.resolveById(reactions._favoriteId);
    reactions._favoriteUpdated.fire({});
}

void ReceiveFavorite(not_null<Main::Session*> session, const QJsonObject &value) {
    if (!value.value("revision").isDouble() || !value.contains("emoji_id")) return;
    auto &state = StateFor(session);
    const auto revision = value.value("revision").toVariant().toLongLong();
    if (revision < 0 || revision < state.favorite.revision) return;
    state.favorite.receive(value.value("emoji_id").toVariant().toULongLong(), revision);
    if (!state.favorite.sent && !state.favorite.desired) ApplyFavorite(session);
}

void RequestFavorite(not_null<Main::Session*> session) {
    auto &state = StateFor(session);
    if (state.favoriteLoading) return;
    state.favoriteLoading = true;
    const auto weak = base::make_weak(session);
    ClientFor(session).communityRequest("GET", u"/reactions/default"_q, {},
        [weak](QJsonDocument doc, QString error, int status) {
            const auto session = weak.get();
            const auto state = FindState(session);
            if (!state) return;
            state->favoriteLoading = false;
            if (error.isEmpty() && status == 200 && doc.object().value("revision").isDouble()
                    && doc.object().value("revision").toVariant().toLongLong() >= 0
                    && doc.object().contains("emoji_id")) {
                ReceiveFavorite(session, doc.object());
                DispatchFavorite(session);
            } else {
                state->favorite.desired.reset();
                for (const auto &answer : state->favoriteAnswers) answer.fail(u"NETWORK_ERROR"_q, 500);
                state->favoriteAnswers.clear();
                ApplyFavorite(session);
            }
        });
}

void BindFavorite(not_null<Main::Session*> session, not_null<Data::Reactions*> reactions) {
    StateFor(session).reactions = reactions;
    ApplyFavorite(session);
    RequestFavorite(session);
}

bool Intercepts(const MTP::details::SerializedRequest &request) {
    const auto type = Mtp::RequestType(request);
    if (type == mtpc_messages_setDefaultReaction) {
        return true;
    }
    if (type != mtpc_messages_setTyping) {
        return false;
    }
    auto reader = Mtp::Reader(request);
    const auto flags = reader.flags();
    (void)reader.read<MTPInputPeer>();
    if (flags & (1 << 0)) {
        (void)reader.read<MTPint>();
    }
    const auto action = reader.read<MTPSendMessageAction>();
    return reader.ok()
        && ((action.type() == mtpc_sendMessageEmojiInteraction)
            || (action.type() == mtpc_sendMessageEmojiInteractionSeen));
}

void Intercept(not_null<MTP::Instance*> instance, mtpRequestId requestId, const MTP::details::SerializedRequest &request) {
    const auto answer = Mtp::Answer(instance, requestId);
    const auto type = Mtp::RequestType(request);
    auto reader = Mtp::Reader(request);
    if (type == mtpc_messages_setTyping) {
        const auto flags = reader.flags();
        const auto inputPeer = reader.read<MTPInputPeer>();
        if (flags & (1 << 0)) {
            (void)reader.read<MTPint>();
        }
        const auto action = reader.read<MTPSendMessageAction>();
        if (!reader.ok()) {
            answer.done(MTP_boolTrue());
            return;
        }
        auto peerId = PeerId(0);
        auto isSelfPeer = false;
        switch (inputPeer.type()) {
        case mtpc_inputPeerUser:
            peerId = peerFromUser(inputPeer.c_inputPeerUser().vuser_id().v);
            break;
        case mtpc_inputPeerSelf:
            isSelfPeer = true;
            break;
        case mtpc_inputPeerChat:
            peerId = peerFromChat(inputPeer.c_inputPeerChat().vchat_id().v);
            break;
        case mtpc_inputPeerChannel:
            peerId = peerFromChannel(inputPeer.c_inputPeerChannel().vchannel_id().v);
            break;
        }
        const auto isInteraction = (action.type() == mtpc_sendMessageEmojiInteraction);
        auto emoji = QString();
        auto messageId = qint64(0);
        auto bunch = QByteArray();
        if (isInteraction) {
            const auto &data = action.c_sendMessageEmojiInteraction();
            emoji = qs(data.vemoticon());
            messageId = data.vmsg_id().v;
            bunch = data.vinteraction().c_dataJSON().vdata().v;
        } else if (action.type() == mtpc_sendMessageEmojiInteractionSeen) {
            emoji = qs(action.c_sendMessageEmojiInteractionSeen().vemoticon());
        }
        crl::on_main([
            instance = QPointer<MTP::Instance>(instance.get()),
            answer,
            peerId,
            isSelfPeer,
            isInteraction,
            emoji,
            messageId,
            bunch
        ] {
            if (!instance) {
                return;
            }
            const auto session = Mtp::SessionFor(instance.data());
            const auto bridge = session ? BridgeFor(session) : nullptr;
            if (session && bridge && !emoji.isEmpty()) {
                const auto resolvedPeer = isSelfPeer ? session->userPeerId() : peerId;
                const auto history = resolvedPeer
                    ? session->data().historyLoaded(resolvedPeer)
                    : nullptr;
                const auto chatId = history ? bridge->chatIdFor(history) : 0;
                if (chatId != 0) {
                    if (isInteraction && messageId > 0) {
                        ClientFor(session).sendEmojiInteraction(
                            chatId,
                            messageId,
                            emoji,
                            bunch,
                            [answer](QJsonDocument, QString error, int status) {
                                if (error.isEmpty()) {
                                    answer.done(MTP_boolTrue());
                                } else {
                                    answer.fail(error, status > 0 ? status : 400);
                                }
                            });
                        return;
                    } else if (!isInteraction) {
                        ClientFor(session).sendEmojiInteractionSeen(
                            chatId,
                            emoji,
                            [answer](QJsonDocument, QString error, int status) {
                                if (error.isEmpty()) {
                                    answer.done(MTP_boolTrue());
                                } else {
                                    answer.fail(error, status > 0 ? status : 400);
                                }
                            });
                        return;
                    }
                }
            }
            answer.done(MTP_boolTrue());
        });
        return;
    }
    const auto reaction = reader.read<MTPReaction>();
    if (!reader.ok()) { answer.fail(u"REACTION_INVALID"_q); return; }
    crl::on_main([instance = QPointer<MTP::Instance>(instance.get()), answer, reaction] {
        if (!instance) return;
        const auto session = Mtp::SessionFor(instance.data());
        if (!session) { answer.fail(u"SESSION_REVOKED"_q, 401); return; }
        const auto id = CatalogIdFor(session, reaction);
        auto &state = StateFor(session);
        if (!id) { answer.fail(u"REACTION_INVALID"_q); return; }
        state.favorite.desired = id;
        state.favoriteAnswers.push_back(answer);
        DispatchFavorite(session);
    });
}

void ClearSession(not_null<Main::Session*> session) {
	States().remove(session);
}

void SendChosen(
		not_null<Main::Session*> session,
		not_null<HistoryItem*> item) {
	auto emojiIds = std::vector<DocumentId>();
	for (const auto &id : item->chosenReactions()) {
		if (const auto emojiId = CatalogIdFor(session, id)) {
			emojiIds.push_back(emojiId);
		}
	}
	if (const auto bridge = CustomBackend::BridgeFor(session)) {
		bridge->setReactions(item, emojiIds);
	}
}

QString AssetUrlFor(not_null<Main::Session*> session, DocumentId id) {
    if (!id) {
        return QString();
    }
    const auto &state = StateFor(session);
    for (const auto &entry : state.catalog) {
        if (entry.id == id) {
            return entry.url;
        }
    }
    for (const auto &entry : state.channelCatalog) {
        if (entry.id == id) {
            return entry.url;
        }
    }
    const auto item = StickerSets::Find(session, id);
    return item ? item->url : QString();
}

QString EmojiFor(not_null<Main::Session*> session, DocumentId id) {
    const auto &map = StateFor(session).emojiByDocumentId;
    const auto i = map.find(id);
    return (i == map.end()) ? QString() : i->second;
}

rpl::producer<> CatalogChanged(not_null<Main::Session*> session) {
    return StateFor(session).catalogChanged.events();
}

void SetChannelAvailableCatalog(
        not_null<Main::Session*> session,
        const std::vector<CatalogItem> &items) {
    auto entries = std::vector<CatalogItem>();
    entries.reserve(items.size());
    for (const auto &item : items) {
        if (!item.id) {
            continue;
        }
        entries.push_back(item);
    }
    auto &state = StateFor(session);
    for (const auto &entry : entries) {
        if (!entry.emoji.isEmpty()) {
            state.emojiByDocumentId[entry.id] = entry.emoji;
        }
        if (!entry.url.isEmpty()) {
            StickerSets::Register(session, entry);
        }
    }
    state.channelCatalog = std::move(entries);
    state.catalogChanged.fire({});
}

std::vector<CatalogItem> ChannelCatalog(not_null<Main::Session*> session) {
    return StateFor(session).channelCatalog;
}

std::vector<CatalogItem> Catalog(not_null<Main::Session*> session) {
    return StateFor(session).catalog;
}

}
