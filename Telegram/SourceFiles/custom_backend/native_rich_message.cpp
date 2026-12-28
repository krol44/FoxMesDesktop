#include "custom_backend/native_rich_message.h"

#include "custom_backend/native_bridge.h"
#include "main/main_session.h"

#include <QtCore/QJsonArray>

namespace CustomBackend::RichMessage {
namespace {

[[nodiscard]] qint64 Number(const QJsonObject &data, const char *key) {
	return data.value(QLatin1String(key)).toVariant().toLongLong();
}

[[nodiscard]] MTPRichText Text(const QJsonValue &value) {
	const auto node = value.toObject();
	const auto type = node.value("type").toString();
	const auto inner = [&] { return Text(node.value("inner")); };
	if (type == u"plain"_q) {
		return MTP_textPlain(MTP_string(node.value("text").toString()));
	} else if (type == u"concat"_q) {
		auto items = QVector<MTPRichText>();
		for (const auto &item : node.value("items").toArray()) {
			items.push_back(Text(item));
		}
		return MTP_textConcat(MTP_vector<MTPRichText>(items));
	} else if (type == u"bold"_q) {
		return MTP_textBold(inner());
	} else if (type == u"italic"_q) {
		return MTP_textItalic(inner());
	} else if (type == u"underline"_q) {
		return MTP_textUnderline(inner());
	} else if (type == u"strike"_q) {
		return MTP_textStrike(inner());
	} else if (type == u"fixed"_q) {
		return MTP_textFixed(inner());
	} else if (type == u"subscript"_q) {
		return MTP_textSubscript(inner());
	} else if (type == u"superscript"_q) {
		return MTP_textSuperscript(inner());
	} else if (type == u"marked"_q) {
		return MTP_textMarked(inner());
	} else if (type == u"spoiler"_q) {
		return MTP_textSpoiler(inner());
	} else if (type == u"url"_q) {
		return MTP_textUrl(
			inner(),
			MTP_string(node.value("url").toString()),
			MTP_long(0));
	} else if (type == u"emoji"_q) {
		return MTP_textCustomEmoji(
			MTP_long(Number(node, "emoji_id")),
			MTP_string(node.value("text").toString()));
	}
	return MTP_textEmpty();
}

[[nodiscard]] MTPPageCaption Caption(const QJsonValue &value) {
	return MTP_pageCaption(
		value.isObject() ? Text(value) : MTP_textEmpty(),
		MTP_textEmpty());
}

struct Media {
	QVector<MTPPhoto> photos;
	QVector<MTPDocument> documents;
	std::vector<uint64> ids;
};

[[nodiscard]] Media CollectMedia(
		not_null<Main::Session*> session,
		const QJsonArray &list) {
	auto result = Media();
	for (const auto &entry : list) {
		const auto media = NativeBridge::AttachmentMedia(
			session,
			entry.toObject());
		auto id = uint64(0);
		media.match([&](const MTPDmessageMediaPhoto &data) {
			if (const auto photo = data.vphoto()) {
				photo->match([&](const MTPDphoto &photo) {
					id = photo.vid().v;
				}, [](const auto &) {});
				result.photos.push_back(*photo);
			}
		}, [&](const MTPDmessageMediaDocument &data) {
			if (const auto document = data.vdocument()) {
				document->match([&](const MTPDdocument &document) {
					id = document.vid().v;
				}, [](const auto &) {});
				result.documents.push_back(*document);
			}
		}, [](const auto &) {});
		result.ids.push_back(id);
	}
	return result;
}

[[nodiscard]] QVector<MTPPageBlock> Blocks(
	const QJsonArray &list,
	const Media &media);

[[nodiscard]] uint64 MediaId(const QJsonObject &block, const Media &media) {
	const auto index = block.value("media").toInt(-1);
	return (index >= 0 && index < int(media.ids.size())) ? media.ids[index] : 0;
}

[[nodiscard]] MTPPageBlock Heading(int level, const MTPRichText &text) {
	switch (level) {
	case 2: return MTP_pageBlockHeading2(text);
	case 3: return MTP_pageBlockHeading3(text);
	case 4: return MTP_pageBlockHeading4(text);
	case 5: return MTP_pageBlockHeading5(text);
	case 6: return MTP_pageBlockHeading6(text);
	}
	return MTP_pageBlockHeading1(text);
}

[[nodiscard]] std::optional<MTPPageBlock> List(
		const QJsonObject &block,
		const Media &media) {
	const auto ordered = block.value("ordered").toBool();
	auto items = QVector<MTPPageListItem>();
	auto orderedItems = QVector<MTPPageListOrderedItem>();
	for (const auto &entry : block.value("items").toArray()) {
		const auto item = entry.toObject();
		const auto blocks = Blocks(item.value("blocks").toArray(), media);
		const auto checkbox = item.value("checkbox").toBool();
		const auto checked = item.value("checked").toBool();
		if (ordered) {
			using Flag = MTPDpageListOrderedItemBlocks::Flag;
			auto flags = MTPDpageListOrderedItemBlocks::Flags();
			if (checkbox) flags |= Flag::f_checkbox;
			if (checked) flags |= Flag::f_checked;
			orderedItems.push_back(MTP_pageListOrderedItemBlocks(
				MTP_flags(flags),
				MTPstring(),
				MTP_vector<MTPPageBlock>(blocks),
				MTPint(),
				MTPstring()));
		} else {
			using Flag = MTPDpageListItemBlocks::Flag;
			auto flags = MTPDpageListItemBlocks::Flags();
			if (checkbox) flags |= Flag::f_checkbox;
			if (checked) flags |= Flag::f_checked;
			items.push_back(MTP_pageListItemBlocks(
				MTP_flags(flags),
				MTP_vector<MTPPageBlock>(blocks)));
		}
	}
	if (!ordered) {
		return items.isEmpty()
			? std::nullopt
			: std::make_optional(MTP_pageBlockList(
				MTP_vector<MTPPageListItem>(items)));
	}
	if (orderedItems.isEmpty()) {
		return std::nullopt;
	}
	using Flag = MTPDpageBlockOrderedList::Flag;
	const auto start = block.value("start").toInt();
	return MTP_pageBlockOrderedList(
		MTP_flags(start > 1 ? Flag::f_start : Flag()),
		MTP_vector<MTPPageListOrderedItem>(orderedItems),
		MTP_int(start),
		MTPstring());
}

[[nodiscard]] MTPPageBlock Table(const QJsonObject &block) {
	auto rows = QVector<MTPPageTableRow>();
	for (const auto &entry : block.value("rows").toArray()) {
		auto cells = QVector<MTPPageTableCell>();
		for (const auto &value : entry.toObject().value("cells").toArray()) {
			const auto cell = value.toObject();
			using Flag = MTPDpageTableCell::Flag;
			auto flags = MTPDpageTableCell::Flags();
			if (cell.value("header").toBool()) flags |= Flag::f_header;
			const auto align = cell.value("align").toString();
			if (align == u"center"_q) flags |= Flag::f_align_center;
			if (align == u"right"_q) flags |= Flag::f_align_right;
			if (cell.value("text").isObject()) flags |= Flag::f_text;
			const auto colspan = cell.value("colspan").toInt();
			const auto rowspan = cell.value("rowspan").toInt();
			if (colspan > 1) flags |= Flag::f_colspan;
			if (rowspan > 1) flags |= Flag::f_rowspan;
			cells.push_back(MTP_pageTableCell(
				MTP_flags(flags),
				Text(cell.value("text")),
				MTP_int(colspan),
				MTP_int(rowspan)));
		}
		rows.push_back(MTP_pageTableRow(MTP_vector<MTPPageTableCell>(cells)));
	}
	return MTP_pageBlockTable(
		MTP_flags(MTPDpageBlockTable::Flag::f_bordered),
		MTP_textEmpty(),
		MTP_vector<MTPPageTableRow>(rows));
}

[[nodiscard]] std::optional<MTPPageBlock> Block(
		const QJsonObject &block,
		const Media &media) {
	const auto type = block.value("type").toString();
	const auto text = [&] { return Text(block.value("text")); };
	if (type == u"title"_q) {
		return MTP_pageBlockTitle(text());
	} else if (type == u"author_date"_q) {
		return MTP_pageBlockAuthorDate(
			Text(block.value("author")),
			MTP_int(block.value("date").toVariant().toLongLong()));
	} else if (type == u"paragraph"_q) {
		return MTP_pageBlockParagraph(text());
	} else if (type == u"heading"_q) {
		return Heading(block.value("level").toInt(), text());
	} else if (type == u"pre"_q) {
		return MTP_pageBlockPreformatted(
			text(),
			MTP_string(block.value("language").toString()));
	} else if (type == u"divider"_q) {
		return MTP_pageBlockDivider();
	} else if (type == u"list"_q) {
		return List(block, media);
	} else if (type == u"blockquote"_q) {
		return MTP_pageBlockBlockquoteBlocks(
			MTP_flags(0),
			MTP_vector<MTPPageBlock>(Blocks(block.value("blocks").toArray(), media)),
			MTP_textEmpty());
	} else if (type == u"details"_q) {
		using Flag = MTPDpageBlockDetails::Flag;
		return MTP_pageBlockDetails(
			MTP_flags(block.value("open").toBool() ? Flag::f_open : Flag()),
			MTP_vector<MTPPageBlock>(Blocks(block.value("blocks").toArray(), media)),
			text());
	} else if (type == u"table"_q) {
		return Table(block);
	} else if (type == u"map"_q) {
		return MTP_pageBlockMap(
			MTP_geoPoint(
				MTP_flags(0),
				MTP_double(block.value("longitude").toDouble()),
				MTP_double(block.value("latitude").toDouble()),
				MTP_long(0),
				MTPint()),
			MTP_int(15),
			MTP_int(600),
			MTP_int(300),
			Caption(block.value("caption")));
	}
	const auto id = MediaId(block, media);
	if (!id) {
		return std::nullopt;
	}
	const auto caption = Caption(block.value("caption"));
	if (type == u"photo"_q) {
		using Flag = MTPDpageBlockPhoto::Flag;
		const auto url = block.value("url").toString();
		auto flags = MTPDpageBlockPhoto::Flags();
		if (!url.isEmpty()) flags |= Flag::f_url;
		if (block.value("spoiler").toBool()) flags |= Flag::f_spoiler;
		return MTP_pageBlockPhoto(
			MTP_flags(flags),
			MTP_long(id),
			caption,
			MTP_string(url),
			MTP_long(0));
	} else if (type == u"video"_q) {
		using Flag = MTPDpageBlockVideo::Flag;
		auto flags = MTPDpageBlockVideo::Flags();
		if (block.value("autoplay").toBool()) flags |= Flag::f_autoplay;
		if (block.value("loop").toBool()) flags |= Flag::f_loop;
		if (block.value("spoiler").toBool()) flags |= Flag::f_spoiler;
		return MTP_pageBlockVideo(MTP_flags(flags), MTP_long(id), caption);
	} else if (type == u"audio"_q) {
		return MTP_pageBlockAudio(MTP_long(id), caption);
	} else if (type == u"document"_q) {
		return MTP_pageBlockDocument(MTP_long(id), caption);
	}
	return std::nullopt;
}

QVector<MTPPageBlock> Blocks(const QJsonArray &list, const Media &media) {
	auto result = QVector<MTPPageBlock>();
	for (const auto &entry : list) {
		if (const auto block = Block(entry.toObject(), media)) {
			result.push_back(*block);
		}
	}
	return result;
}

} // namespace

MTPRichMessage Build(
		not_null<Main::Session*> session,
		const QJsonObject &article) {
	const auto media = CollectMedia(session, article.value("media").toArray());
	using Flag = MTPDrichMessage::Flag;
	return MTP_richMessage(
		MTP_flags(article.value("part").toBool() ? Flag::f_part : Flag()),
		MTP_vector<MTPPageBlock>(Blocks(article.value("blocks").toArray(), media)),
		MTP_vector<MTPPhoto>(media.photos),
		MTP_vector<MTPDocument>(media.documents));
}


namespace {

[[nodiscard]] QJsonObject RichTextToJson(const MTPRichText &text) {
	return text.match([](const MTPDtextEmpty &) {
		return QJsonObject{ { "type", u"plain"_q }, { "text", QString() } };
	}, [](const MTPDtextPlain &data) {
		return QJsonObject{ { "type", u"plain"_q }, { "text", qs(data.vtext()) } };
	}, [](const MTPDtextBold &data) {
		return QJsonObject{ { "type", u"bold"_q }, { "inner", RichTextToJson(data.vtext()) } };
	}, [](const MTPDtextItalic &data) {
		return QJsonObject{ { "type", u"italic"_q }, { "inner", RichTextToJson(data.vtext()) } };
	}, [](const MTPDtextUnderline &data) {
		return QJsonObject{ { "type", u"underline"_q }, { "inner", RichTextToJson(data.vtext()) } };
	}, [](const MTPDtextStrike &data) {
		return QJsonObject{ { "type", u"strike"_q }, { "inner", RichTextToJson(data.vtext()) } };
	}, [](const MTPDtextFixed &data) {
		return QJsonObject{ { "type", u"fixed"_q }, { "inner", RichTextToJson(data.vtext()) } };
	}, [](const MTPDtextSubscript &data) {
		return QJsonObject{ { "type", u"subscript"_q }, { "inner", RichTextToJson(data.vtext()) } };
	}, [](const MTPDtextSuperscript &data) {
		return QJsonObject{ { "type", u"superscript"_q }, { "inner", RichTextToJson(data.vtext()) } };
	}, [](const MTPDtextMarked &data) {
		return QJsonObject{ { "type", u"marked"_q }, { "inner", RichTextToJson(data.vtext()) } };
	}, [](const MTPDtextSpoiler &data) {
		return QJsonObject{ { "type", u"spoiler"_q }, { "inner", RichTextToJson(data.vtext()) } };
	}, [](const MTPDtextUrl &data) {
		return QJsonObject{
			{ "type", u"url"_q },
			{ "url", qs(data.vurl()) },
			{ "inner", RichTextToJson(data.vtext()) },
		};
	}, [](const MTPDtextCustomEmoji &data) {
		return QJsonObject{
			{ "type", u"emoji"_q },
			{ "emoji_id", qint64(data.vdocument_id().v) },
			{ "text", qs(data.valt()) },
		};
	}, [](const MTPDtextConcat &data) {
		auto items = QJsonArray();
		for (const auto &item : data.vtexts().v) {
			items.push_back(RichTextToJson(item));
		}
		return QJsonObject{ { "type", u"concat"_q }, { "items", items } };
	}, [](const auto &) {
		return QJsonObject{ { "type", u"plain"_q }, { "text", QString() } };
	});
}

[[nodiscard]] QJsonValue CaptionToJson(const MTPPageCaption &caption) {
	return caption.match([](const MTPDpageCaption &data) -> QJsonValue {
		if (data.vtext().type() == mtpc_textEmpty) {
			return QJsonValue();
		}
		return RichTextToJson(data.vtext());
	});
}

constexpr auto kAttachmentMediaIdOffset = qint64(1000000000000000LL);

[[nodiscard]] qint64 AttachmentIdFromMediaId(qint64 mediaId) {
	if (mediaId > kAttachmentMediaIdOffset) {
		return mediaId - kAttachmentMediaIdOffset;
	}
	return (mediaId > 0) ? mediaId : 0;
}

struct JsonMediaCollector {
	QJsonArray media;
	QHash<qint64, int> indexById;

	int add(qint64 rawMediaId) {
		const auto id = AttachmentIdFromMediaId(rawMediaId);
		if (id <= 0) {
			return -1;
		}
		const auto it = indexById.constFind(id);
		if (it != indexById.constEnd()) {
			return it.value();
		}
		const auto idx = media.size();
		media.push_back(QJsonObject{ { "id", id } });
		indexById.insert(id, idx);
		return idx;
	}
};

void AppendBlocksToJson(
	const QVector<MTPPageBlock> &blocks,
	JsonMediaCollector &media,
	QJsonArray &out);

[[nodiscard]] QJsonArray BlocksToJson(
		const QVector<MTPPageBlock> &blocks,
		JsonMediaCollector &media) {
	auto out = QJsonArray();
	AppendBlocksToJson(blocks, media, out);
	return out;
}

void AppendBlockToJson(
		const MTPPageBlock &block,
		JsonMediaCollector &media,
		QJsonArray &out) {
	const auto push = [&](std::optional<QJsonObject> obj) {
		if (obj) {
			out.push_back(*obj);
		}
	};
	push(block.match([&](const MTPDpageBlockTitle &data) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"title"_q }, { "text", RichTextToJson(data.vtext()) } };
	}, [](const MTPDpageBlockSubtitle &data) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"heading"_q }, { "level", 2 }, { "text", RichTextToJson(data.vtext()) } };
	}, [](const MTPDpageBlockParagraph &data) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"paragraph"_q }, { "text", RichTextToJson(data.vtext()) } };
	}, [](const MTPDpageBlockHeading1 &data) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"heading"_q }, { "level", 1 }, { "text", RichTextToJson(data.vtext()) } };
	}, [](const MTPDpageBlockHeading2 &data) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"heading"_q }, { "level", 2 }, { "text", RichTextToJson(data.vtext()) } };
	}, [](const MTPDpageBlockHeading3 &data) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"heading"_q }, { "level", 3 }, { "text", RichTextToJson(data.vtext()) } };
	}, [](const MTPDpageBlockHeading4 &data) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"heading"_q }, { "level", 4 }, { "text", RichTextToJson(data.vtext()) } };
	}, [](const MTPDpageBlockHeading5 &data) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"heading"_q }, { "level", 5 }, { "text", RichTextToJson(data.vtext()) } };
	}, [](const MTPDpageBlockHeading6 &data) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"heading"_q }, { "level", 6 }, { "text", RichTextToJson(data.vtext()) } };
	}, [](const MTPDpageBlockPreformatted &data) -> std::optional<QJsonObject> {
		return QJsonObject{
			{ "type", u"pre"_q },
			{ "text", RichTextToJson(data.vtext()) },
			{ "language", qs(data.vlanguage()) },
		};
	}, [](const MTPDpageBlockDivider &) -> std::optional<QJsonObject> {
		return QJsonObject{ { "type", u"divider"_q } };
	}, [](const MTPDpageBlockBlockquote &data) -> std::optional<QJsonObject> {
		return QJsonObject{
			{ "type", u"blockquote"_q },
			{ "blocks", QJsonArray{ QJsonObject{ { "type", u"paragraph"_q }, { "text", RichTextToJson(data.vtext()) } } } },
		};
	}, [&](const MTPDpageBlockBlockquoteBlocks &data) -> std::optional<QJsonObject> {
		return QJsonObject{
			{ "type", u"blockquote"_q },
			{ "blocks", BlocksToJson(data.vblocks().v, media) },
		};
	}, [&](const MTPDpageBlockDetails &data) -> std::optional<QJsonObject> {
		return QJsonObject{
			{ "type", u"details"_q },
			{ "open", data.is_open() },
			{ "text", RichTextToJson(data.vtitle()) },
			{ "blocks", BlocksToJson(data.vblocks().v, media) },
		};
	}, [&](const MTPDpageBlockList &data) -> std::optional<QJsonObject> {
		auto items = QJsonArray();
		for (const auto &entry : data.vitems().v) {
			entry.match([&](const MTPDpageListItemText &it) {
				items.push_back(QJsonObject{
					{ "blocks", QJsonArray{ QJsonObject{ { "type", u"paragraph"_q }, { "text", RichTextToJson(it.vtext()) } } } },
				});
			}, [&](const MTPDpageListItemBlocks &it) {
				auto obj = QJsonObject{ { "blocks", BlocksToJson(it.vblocks().v, media) } };
				if (it.is_checkbox()) obj.insert("checkbox", true);
				if (it.is_checked()) obj.insert("checked", true);
				items.push_back(obj);
			});
		}
		return QJsonObject{ { "type", u"list"_q }, { "ordered", false }, { "items", items } };
	}, [&](const MTPDpageBlockOrderedList &data) -> std::optional<QJsonObject> {
		auto items = QJsonArray();
		for (const auto &entry : data.vitems().v) {
			entry.match([&](const MTPDpageListOrderedItemText &it) {
				items.push_back(QJsonObject{
					{ "blocks", QJsonArray{ QJsonObject{ { "type", u"paragraph"_q }, { "text", RichTextToJson(it.vtext()) } } } },
				});
			}, [&](const MTPDpageListOrderedItemBlocks &it) {
				auto obj = QJsonObject{ { "blocks", BlocksToJson(it.vblocks().v, media) } };
				if (it.is_checkbox()) obj.insert("checkbox", true);
				if (it.is_checked()) obj.insert("checked", true);
				items.push_back(obj);
			});
		}
		auto obj = QJsonObject{ { "type", u"list"_q }, { "ordered", true }, { "items", items } };
		if (const auto start = data.vstart()) {
			obj.insert("start", start->v);
		}
		return obj;
	}, [](const MTPDpageBlockTable &data) -> std::optional<QJsonObject> {
		auto rows = QJsonArray();
		for (const auto &row : data.vrows().v) {
			auto cells = QJsonArray();
			for (const auto &cell : row.c_pageTableRow().vcells().v) {
				const auto &c = cell.c_pageTableCell();
				auto obj = QJsonObject();
				if (c.is_header()) obj.insert("header", true);
				if (c.is_align_center()) obj.insert("align", u"center"_q);
				else if (c.is_align_right()) obj.insert("align", u"right"_q);
				if (const auto t = c.vtext()) obj.insert("text", RichTextToJson(*t));
				if (const auto cs = c.vcolspan()) obj.insert("colspan", cs->v);
				if (const auto rs = c.vrowspan()) obj.insert("rowspan", rs->v);
				cells.push_back(obj);
			}
			rows.push_back(QJsonObject{ { "cells", cells } });
		}
		return QJsonObject{ { "type", u"table"_q }, { "rows", rows } };
	}, [](const MTPDpageBlockMap &data) -> std::optional<QJsonObject> {
		return data.vgeo().match([&](const MTPDgeoPoint &geo) -> std::optional<QJsonObject> {
			auto obj = QJsonObject{
				{ "type", u"map"_q },
				{ "latitude", geo.vlat().v },
				{ "longitude", geo.vlong().v },
			};
			if (const auto cap = CaptionToJson(data.vcaption()); !cap.isNull()) {
				obj.insert("caption", cap);
			}
			return obj;
		}, [](const auto &) -> std::optional<QJsonObject> {
			return std::nullopt;
		});
	}, [](const MTPDinputPageBlockMap &data) -> std::optional<QJsonObject> {
		return data.vgeo().match([&](const MTPDinputGeoPoint &geo) -> std::optional<QJsonObject> {
			auto obj = QJsonObject{
				{ "type", u"map"_q },
				{ "latitude", geo.vlat().v },
				{ "longitude", geo.vlong().v },
			};
			if (const auto cap = CaptionToJson(data.vcaption()); !cap.isNull()) {
				obj.insert("caption", cap);
			}
			return obj;
		}, [](const auto &) -> std::optional<QJsonObject> {
			return std::nullopt;
		});
	}, [&](const MTPDpageBlockPhoto &data) -> std::optional<QJsonObject> {
		const auto idx = media.add(data.vphoto_id().v);
		if (idx < 0) return std::nullopt;
		auto obj = QJsonObject{ { "type", u"photo"_q }, { "media", idx } };
		if (const auto cap = CaptionToJson(data.vcaption()); !cap.isNull()) obj.insert("caption", cap);
		if (data.is_spoiler()) obj.insert("spoiler", true);
		return obj;
	}, [&](const MTPDpageBlockVideo &data) -> std::optional<QJsonObject> {
		const auto idx = media.add(data.vvideo_id().v);
		if (idx < 0) return std::nullopt;
		auto obj = QJsonObject{ { "type", u"video"_q }, { "media", idx } };
		if (const auto cap = CaptionToJson(data.vcaption()); !cap.isNull()) obj.insert("caption", cap);
		if (data.is_spoiler()) obj.insert("spoiler", true);
		return obj;
	}, [&](const MTPDpageBlockAudio &data) -> std::optional<QJsonObject> {
		const auto idx = media.add(data.vaudio_id().v);
		if (idx < 0) return std::nullopt;
		auto obj = QJsonObject{ { "type", u"audio"_q }, { "media", idx } };
		if (const auto cap = CaptionToJson(data.vcaption()); !cap.isNull()) obj.insert("caption", cap);
		return obj;
	}, [&](const MTPDpageBlockDocument &data) -> std::optional<QJsonObject> {
		const auto idx = media.add(data.vdocument_id().v);
		if (idx < 0) return std::nullopt;
		auto obj = QJsonObject{ { "type", u"file"_q }, { "media", idx } };
		if (const auto cap = CaptionToJson(data.vcaption()); !cap.isNull()) obj.insert("caption", cap);
		return obj;
	}, [&](const MTPDpageBlockCollage &data) -> std::optional<QJsonObject> {
		AppendBlocksToJson(data.vitems().v, media, out);
		return std::nullopt;
	}, [&](const MTPDpageBlockSlideshow &data) -> std::optional<QJsonObject> {
		AppendBlocksToJson(data.vitems().v, media, out);
		return std::nullopt;
	}, [](const auto &) -> std::optional<QJsonObject> {
		return std::nullopt;
	}));
}

void AppendBlocksToJson(
		const QVector<MTPPageBlock> &blocks,
		JsonMediaCollector &media,
		QJsonArray &out) {
	for (const auto &block : blocks) {
		AppendBlockToJson(block, media, out);
	}
}

} // namespace

QJsonObject ToJson(const MTPInputRichMessage &richMessage) {
	return richMessage.match([](const MTPDinputRichMessage &data) {
		auto collector = JsonMediaCollector();
		const auto blocks = BlocksToJson(data.vblocks().v, collector);
		return QJsonObject{
			{ "blocks", blocks },
			{ "media", collector.media },
		};
	}, [](const auto &) {
		return QJsonObject{
			{ "blocks", QJsonArray() },
			{ "media", QJsonArray() },
		};
	});
}

} // namespace CustomBackend::RichMessage
