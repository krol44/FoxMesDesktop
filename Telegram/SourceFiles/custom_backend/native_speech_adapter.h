#pragma once

#include "data/data_file_origin.h"
#include "mtproto/core_types.h"

#include <memory>

class DownloadLocation;
class FileLoader;
class QString;
class QUrl;

namespace Main {
class Session;
}

namespace MTP {
class Instance;
namespace details {
class SerializedRequest;
}
}

namespace CustomBackend::Speech {

[[nodiscard]] bool Intercepts(const MTP::details::SerializedRequest &request);

void Intercept(
	not_null<MTP::Instance*> instance,
	mtpRequestId requestId,
	const MTP::details::SerializedRequest &request);

[[nodiscard]] bool CatalogConnected(not_null<Main::Session*> session);

[[nodiscard]] bool VoiceCloudInEffect(not_null<Main::Session*> session);

[[nodiscard]] bool IsPublicModelUrl(const QUrl &url);

[[nodiscard]] std::unique_ptr<FileLoader> CreateModelLoader(
	not_null<Main::Session*> session,
	const DownloadLocation &location,
	Data::FileOrigin origin,
	const QString &toFile);

}
