#include "custom_backend/native_speech_adapter.h"

#include "base/debug_log.h"
#include "custom_backend/native_mtp_router.h"
#include "custom_backend/native_runtime.h"
#include "mtproto/mtp_instance.h"
#include "speech/speech_model_rules.h"
#include "storage/file_download_web.h"
#include "ui/image/image_location.h"

#include <QtCore/QByteArray>
#include <QtCore/QPointer>
#include <QtCore/QStringList>
#include <QtCore/QUrl>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <algorithm>
#include <memory>
#include <vector>

namespace CustomBackend::Speech {
namespace {

constexpr auto kRequestTimeoutMs = 30 * 1000;
constexpr auto kMaxManifestBytes = qint64(64 * 1024);
constexpr auto kModelVersion = int32(1);

struct NetworkState {
	std::unique_ptr<QNetworkAccessManager> manager;
	std::vector<QPointer<QNetworkReply>> active;
	bool registered = false;
	bool shuttingDown = false;
};

struct ModelItem {
	QString fileName;
	std::vector<QString> codes;
	uint64 documentId = 0;
	int64 size = 0;
};

[[nodiscard]] QString ModelsBaseUrl() {
	return u"https://cdn.foxtail.ing/tinyasr-models/"_q;
}

[[nodiscard]] NetworkState &Network() {
	static auto state = NetworkState();
	if (!state.registered && !state.shuttingDown) {
		state.registered = true;
		CustomBackend::ReleaseOnQuit([] {
			auto &s = Network();
			s.shuttingDown = true;
			for (const auto &reply : base::take(s.active)) {
				if (reply) {
					reply->disconnect();
					reply->abort();
					delete reply.data();
				}
			}
			s.manager.reset();
		});
	}
	if (!state.shuttingDown && !state.manager) {
		state.manager = std::make_unique<QNetworkAccessManager>();
	}
	return state;
}

void TrackReply(QNetworkReply *reply) {
	auto &active = Network().active;
	active.erase(
		std::remove_if(
			active.begin(),
			active.end(),
			[](const QPointer<QNetworkReply> &item) { return item.isNull(); }),
		active.end());
	active.emplace_back(reply);
}

[[nodiscard]] QNetworkRequest MakeRequest(const QUrl &url) {
	auto request = QNetworkRequest(url);
	request.setTransferTimeout(kRequestTimeoutMs);
	request.setAttribute(
		QNetworkRequest::RedirectPolicyAttribute,
		QNetworkRequest::NoLessSafeRedirectPolicy);
	request.setAttribute(
		QNetworkRequest::CacheLoadControlAttribute,
		QNetworkRequest::AlwaysNetwork);
	return request;
}

[[nodiscard]] bool IsHex64(const QString &value) {
	if (value.size() != 64) {
		return false;
	}
	for (const auto ch : value) {
		const auto code = ch.unicode();
		const auto ok = (code >= u'0' && code <= u'9')
			|| (code >= u'a' && code <= u'f');
		if (!ok) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool IsSafeModelFileName(const QString &name) {
	if (name.isEmpty() || name.size() > 200 || name.contains(u"..")) {
		return false;
	}
	if (!::Speech::IsSafeFileName(name)) {
		return false;
	}
	const auto payload = name.endsWith(u".gz"_q, Qt::CaseInsensitive)
		? name.chopped(3)
		: name;
	return (payload == u"silero_vad.onnx"_q)
		|| (payload == u"tinylid.bin"_q)
		|| (payload == u"tinypar.tpar"_q)
		|| payload.endsWith(u".tzf"_q);
}

[[nodiscard]] bool IsSubtagPart(const QString &part) {
	if (part.size() > 3) {
		return true;
	}
	for (const auto ch : part) {
		const auto code = ch.unicode();
		if ((code >= u'A' && code <= u'Z') || (code >= u'0' && code <= u'9')) {
			return true;
		}
	}
	return false;
}

[[nodiscard]] std::vector<QString> CodesForFileName(const QString &name) {
	const auto payload = name.endsWith(u".gz"_q, Qt::CaseInsensitive)
		? name.chopped(3)
		: name;
	if (payload == u"silero_vad.onnx"_q) {
		return { u"silero-vad"_q };
	} else if (payload == u"tinylid.bin"_q) {
		return { u"tinylid"_q };
	} else if (payload == u"tinypar.tpar"_q) {
		return { u"tinypar"_q };
	} else if (!payload.endsWith(u".tzf"_q)) {
		return {};
	}
	auto stem = payload.chopped(4);
	auto parts = QStringList();
	if (stem.contains(u'+')) {
		if (stem.endsWith(u'+')) {
			stem.chop(1);
		}
		parts = stem.split(u'+', Qt::SkipEmptyParts);
	} else {
		const auto split = stem.split(u'-', Qt::SkipEmptyParts);
		const auto hasSubtag = (split.size() >= 2)
			&& std::any_of(
				split.begin() + 1,
				split.end(),
				IsSubtagPart);
		parts = hasSubtag ? QStringList{ stem } : split;
	}
	auto result = std::vector<QString>();
	result.reserve(parts.size());
	for (const auto &part : parts) {
		if (!::Speech::IsSafeCode(part)) {
			return {};
		}
		result.push_back(part);
	}
	return result;
}

[[nodiscard]] uint64 DocumentIdFromHash(const QString &sha256) {
	auto ok = false;
	const auto value = QStringView(sha256).first(16).toULongLong(&ok, 16);
	if (!ok) {
		return 0;
	}
	return value ? value : uint64(1);
}

[[nodiscard]] std::vector<ModelItem> ParseManifest(const QByteArray &data) {
	auto result = std::vector<ModelItem>();
	const auto text = QString::fromUtf8(data);
	const auto lines = text.split(u'\n', Qt::SkipEmptyParts);
	for (const auto &rawLine : lines) {
		const auto line = rawLine.trimmed();
		if (line.isEmpty()) {
			continue;
		}
		auto sep = -1;
		for (auto i = 0; i != line.size(); ++i) {
			if (line[i].isSpace()) {
				sep = i;
				break;
			}
		}
		if (sep <= 0) {
			continue;
		}
		const auto sha256 = line.left(sep).trimmed().toLower();
		const auto fileName = line.mid(sep).trimmed();
		if (!IsHex64(sha256) || !IsSafeModelFileName(fileName)) {
			continue;
		}
		auto codes = CodesForFileName(fileName);
		const auto id = DocumentIdFromHash(sha256);
		if (codes.empty() || !id) {
			continue;
		}
		result.push_back({
			.fileName = fileName,
			.codes = std::move(codes),
			.documentId = id,
		});
	}
	return result;
}

[[nodiscard]] bool HasEntryKind(
		const std::vector<ModelItem> &items,
		::Speech::EntryKind kind) {
	for (const auto &item : items) {
		const auto key = ::Speech::SetKey(item.codes);
		if (::Speech::KindOf(key) == kind) {
			return true;
		}
	}
	return false;
}

[[nodiscard]] int64 ResponseContentLength(QNetworkReply *reply) {
	const auto header = reply->header(QNetworkRequest::ContentLengthHeader);
	if (header.isValid()) {
		return header.toLongLong();
	}
	auto ok = false;
	const auto raw = reply->rawHeader("Content-Length").trimmed().toLongLong(&ok);
	return ok ? raw : 0;
}

[[nodiscard]] MTPVector<MTPTranscriptionModel> BuildModelsResponse(
		const std::vector<ModelItem> &items) {
	auto list = QVector<MTPTranscriptionModel>();
	list.reserve(int(items.size()));
	for (const auto &item : items) {
		auto languages = QVector<MTPstring>();
		languages.reserve(int(item.codes.size()));
		for (const auto &code : item.codes) {
			languages.push_back(MTP_string(code));
		}
		const auto mime = item.fileName.endsWith(u".gz"_q, Qt::CaseInsensitive)
			? u"application/gzip"_q
			: u"application/octet-stream"_q;
		const auto fileReference = item.fileName.toUtf8();
		const auto attributes = QVector<MTPDocumentAttribute>{
			MTP_documentAttributeFilename(MTP_string(item.fileName)),
		};
		const auto document = MTP_document(
			MTP_flags(0),
			MTP_long(item.documentId),
			MTP_long(0),
			MTP_bytes(fileReference),
			MTP_int(0),
			MTP_string(mime),
			MTP_long(item.size),
			MTPVector<MTPPhotoSize>(),
			MTPVector<MTPVideoSize>(),
			MTP_int(1),
			MTP_vector<MTPDocumentAttribute>(attributes));
		list.push_back(MTP_transcriptionModel(
			document,
			MTP_vector<MTPstring>(std::move(languages)),
			MTP_int(kModelVersion)));
	}
	return MTP_vector<MTPTranscriptionModel>(std::move(list));
}

[[nodiscard]] QString ParseFileNameFromReference(const QByteArray &reference) {
	if (reference.isEmpty()) {
		return QString();
	}
	const auto fileName = QString::fromUtf8(reference).trimmed();
	return IsSafeModelFileName(fileName) ? fileName : QString();
}

void FetchCatalog(const Mtp::Answer &answer) {
	auto &net = Network();
	if (net.shuttingDown || !net.manager) {
		answer.fail(u"SPEECH_CATALOG_UNAVAILABLE"_q, 503);
		return;
	}
	auto *manifestReply = net.manager->get(
		MakeRequest(QUrl(ModelsBaseUrl() + u"version.txt"_q)));
	TrackReply(manifestReply);
	QObject::connect(
		manifestReply,
		&QNetworkReply::finished,
		manifestReply,
		[manifestReply, answer] {
			const auto guard = gsl::finally([manifestReply] {
				manifestReply->deleteLater();
			});
			const auto status = manifestReply->attribute(
				QNetworkRequest::HttpStatusCodeAttribute).toInt();
			if (manifestReply->error() != QNetworkReply::NoError
				|| status != 200) {
				LOG(("Speech Error: manifest request failed, status %1, error %2."
					).arg(status
					).arg(manifestReply->errorString()));
				answer.fail(u"SPEECH_CATALOG_UNAVAILABLE"_q, 503);
				return;
			}
			const auto body = manifestReply->read(kMaxManifestBytes + 1);
			if (body.isEmpty() || body.size() > kMaxManifestBytes) {
				answer.fail(u"SPEECH_CATALOG_UNAVAILABLE"_q, 503);
				return;
			}
			auto items = ParseManifest(body);
			if (items.empty()
				|| !HasEntryKind(items, ::Speech::EntryKind::Recognizer)
				|| !HasEntryKind(items, ::Speech::EntryKind::Vad)) {
				LOG(("Speech Error: manifest missing required models."));
				answer.fail(u"SPEECH_CATALOG_UNAVAILABLE"_q, 503);
				return;
			}
			auto &net = Network();
			if (net.shuttingDown || !net.manager) {
				answer.fail(u"SPEECH_CATALOG_UNAVAILABLE"_q, 503);
				return;
			}
			struct HeadBatch {
				Mtp::Answer answer;
				std::vector<ModelItem> items;
				std::vector<QPointer<QNetworkReply>> replies;
				int remaining = 0;
				bool failed = false;
			};
			const auto batch = std::make_shared<HeadBatch>(HeadBatch{
				.answer = answer,
				.items = std::move(items),
			});
			batch->remaining = int(batch->items.size());
			batch->replies.reserve(batch->items.size());
			for (auto i = 0; i != int(batch->items.size()); ++i) {
				const auto url = QUrl(ModelsBaseUrl() + batch->items[i].fileName);
				auto *headReply = net.manager->head(MakeRequest(url));
				TrackReply(headReply);
				batch->replies.emplace_back(headReply);
				QObject::connect(
					headReply,
					&QNetworkReply::finished,
					headReply,
					[headReply, batch, i] {
						const auto guard = gsl::finally([headReply] {
							headReply->deleteLater();
						});
						if (batch->failed) {
							return;
						}
						const auto status = headReply->attribute(
							QNetworkRequest::HttpStatusCodeAttribute).toInt();
						const auto size = ResponseContentLength(headReply);
						if (headReply->error() != QNetworkReply::NoError
							|| status != 200
							|| size <= 0
							|| size > ::Speech::kMaxDocumentSize) {
							LOG(("Speech Error: model HEAD failed for '%1', status %2, size %3."
								).arg(batch->items[i].fileName
								).arg(status
								).arg(size));
							batch->failed = true;
							for (const auto &other : base::take(batch->replies)) {
								if (other && other.data() != headReply) {
									other->disconnect();
									other->abort();
									other->deleteLater();
								}
							}
							batch->answer.fail(u"SPEECH_CATALOG_UNAVAILABLE"_q, 503);
							return;
						}
						batch->items[i].size = size;
						if (--batch->remaining == 0) {
							batch->answer.done(BuildModelsResponse(batch->items));
						}
					});
			}
		});
}

} // namespace

bool Intercepts(const MTP::details::SerializedRequest &request) {
	switch (Mtp::RequestType(request)) {
	case mtpc_messages_getTranscriptionModels:
	case mtpc_messages_transcribeAudio:
	case mtpc_messages_rateTranscribedAudio:
		return true;
	default:
		return false;
	}
}

void Intercept(
		not_null<MTP::Instance*> instance,
		mtpRequestId requestId,
		const MTP::details::SerializedRequest &request) {
	const auto answer = Mtp::Answer(instance, requestId);
	switch (Mtp::RequestType(request)) {
	case mtpc_messages_getTranscriptionModels:
		FetchCatalog(answer);
		return;
	case mtpc_messages_transcribeAudio:
		answer.fail(u"TRANSCRIPTION_UNAVAILABLE"_q, 400);
		return;
	case mtpc_messages_rateTranscribedAudio:
		answer.done(MTP_boolFalse());
		return;
	default:
		answer.fail(u"METHOD_INVALID"_q, 400);
		return;
	}
}

bool CatalogConnected(not_null<Main::Session*> session) {
	Q_UNUSED(session);
	return true;
}

bool VoiceCloudInEffect(not_null<Main::Session*> session) {
	Q_UNUSED(session);
	return false;
}

bool IsPublicModelUrl(const QUrl &url) {
	if (!url.isValid()) {
		return false;
	}
	const auto base = QUrl(ModelsBaseUrl());
	return (url.scheme().compare(base.scheme(), Qt::CaseInsensitive) == 0)
		&& (url.host().compare(base.host(), Qt::CaseInsensitive) == 0)
		&& (url.port(-1) == base.port(-1))
		&& url.path().startsWith(base.path());
}

std::unique_ptr<FileLoader> CreateModelLoader(
		not_null<Main::Session*> session,
		const DownloadLocation &location,
		Data::FileOrigin origin,
		const QString &toFile) {
	if (!std::holds_alternative<Data::FileOriginTranscriptionModels>(origin.data)) {
		return nullptr;
	}
	const auto fileName = ParseFileNameFromReference(location.fileReference());
	if (fileName.isEmpty()) {
		return nullptr;
	}
	return std::make_unique<webFileLoader>(
		session,
		ModelsBaseUrl() + fileName,
		toFile,
		WebRequestType::FullLoad);
}

} // namespace CustomBackend::Speech
