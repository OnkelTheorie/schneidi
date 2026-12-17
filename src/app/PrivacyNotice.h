// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Privacy notice: what schneidi sends where (Help › Privacy…, the same text as PRIVACY.md in the repository) and the
// question before the first request to a cloud AI provider (the chat, translating subtitles). schneidi has no server of
// its own and no telemetry: everything that leaves the computer is listed here. Keep this, PRIVACY.md and the code in
// step (tests/test_privacy_notice.cpp checks that every cloud provider and download host is named).

#include <QString>

class QWidget;
namespace Ai { struct Endpoint; }

namespace PrivacyNotice {

// The whole notice as HTML in the UI language
QString html();
// Help › Privacy…: the notice in a dialog
void show(QWidget* parent);

// What is about to be sent
enum class Use { Chat, Subtitles };
// Before the first request of this use to a cloud provider (once per provider and host, kept in the settings unless
// remember is false - test runs): says what goes there, with a button for the whole notice. Local servers (Ollama on
// this computer) never ask. true = go ahead
bool confirmSend(QWidget* parent, const Ai::Endpoint& e, Use use, bool remember);

// The settings key of the providers already confirmed ("provider|host" per entry)
inline constexpr const char* kAcceptedKey = "ai/chat/privacyAccepted";

} // namespace PrivacyNotice
