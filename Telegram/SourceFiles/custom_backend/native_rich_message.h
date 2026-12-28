#pragma once

#include "scheme.h"

#include <QtCore/QJsonObject>

namespace Main {
class Session;
}

namespace CustomBackend::RichMessage {

[[nodiscard]] MTPRichMessage Build(
	not_null<Main::Session*> session,
	const QJsonObject &article);

[[nodiscard]] QJsonObject ToJson(const MTPInputRichMessage &richMessage);

} // namespace CustomBackend::RichMessage
