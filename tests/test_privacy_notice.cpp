// SPDX-License-Identifier: AGPL-3.0-only
// Privacy notice (app/PrivacyNotice.h, PRIVACY.md): every host schneidi's code talks to is named in both, the
// English notice has no German left, local servers and confirmed providers never ask.
#include "check.h"
#include "app/AiProvider.h"
#include "app/PrivacyNotice.h"
#include "core/I18n.h"

#include <QApplication>
#include <QFile>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QUrl>

namespace {

QString readSource(const QString& rel)
{
    QFile f(Check::sourceDir() + "/" + rel);
    CHECK(f.open(QIODevice::ReadOnly));
    return QString::fromUtf8(f.readAll());
}

// Hosts of the https addresses in a source file (downloads, update check)
QSet<QString> hostsIn(const QString& rel)
{
    QSet<QString> hosts;
    // Without comments: a URL in a note (a model not offered yet) is no connection
    static const QRegularExpression comments("(?<!:)//[^\n]*|/\\*.*?\\*/", QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression re("https://([a-zA-Z0-9.-]+)");
    const QString code = readSource(rel).remove(comments);
    for (auto it = re.globalMatch(code); it.hasNext();) hosts << it.next().captured(1);
    return hosts;
}

QSet<QString> expectedHosts()
{
    QSet<QString> hosts = hostsIn("src/engine/Extensions.cpp") + hostsIn("src/app/UpdateCheck.cpp");
    hosts.remove("example.org"); // placeholders in help texts, no connection
    for (const Ai::Preset& p : Ai::presets())
        if (!p.address.isEmpty() && !Ai::isLocal(p.address)) hosts << QUrl(p.address).host();
    return hosts;
}

void testHostsNamed()
{
    const QSet<QString> hosts = expectedHosts();
    CHECK(hosts.contains("api.github.com"));
    CHECK(hosts.contains("api.anthropic.com"));
    CHECK(hosts.contains("huggingface.co"));
    CHECK(!hosts.contains("storage.googleapis.com")); // only in a comment (sound events not downloadable yet)
    const QString markdown = readSource("PRIVACY.md");
    for (const char* lang : {"de", "en"}) {
        I18n::switchTo(lang);
        const QString html = PrivacyNotice::html();
        for (const QString& h : hosts) {
            if (!html.contains(h)) qWarning() << lang << "notice misses" << h;
            CHECK(html.contains(h));
        }
    }
    for (const QString& h : hosts) {
        if (!markdown.contains(h)) qWarning() << "PRIVACY.md misses" << h;
        CHECK(markdown.contains(h));
    }
}

void testEnglishComplete()
{
    I18n::switchTo("en");
    const QString html = PrivacyNotice::html();
    CHECK(html.contains("Privacy"));
    for (const char* german : {"Rechner", "Anbieter", "Datenschutz", "schickt", " und "}) {
        if (html.contains(QString::fromUtf8(german))) qWarning() << "German left in the English notice:" << german;
        CHECK(!html.contains(QString::fromUtf8(german)));
    }
    I18n::switchTo("de");
    CHECK(PrivacyNotice::html().contains("Datenschutz"));
}

// The answer belongs to its use: yes to subtitles does not open the chat (it sends much more), yes to the chat covers
// subtitles; local servers never ask
void testScope()
{
    QSettings().remove(PrivacyNotice::kAcceptedKey);
    Ai::Endpoint cloud;
    cloud.provider = "claude";
    cloud.address = "https://api.anthropic.com";
    CHECK(PrivacyNotice::needsQuestion(cloud, PrivacyNotice::Use::Chat));
    CHECK(PrivacyNotice::needsQuestion(cloud, PrivacyNotice::Use::Subtitles));
    PrivacyNotice::rememberYes(cloud, PrivacyNotice::Use::Subtitles);
    CHECK(!PrivacyNotice::needsQuestion(cloud, PrivacyNotice::Use::Subtitles));
    CHECK(PrivacyNotice::needsQuestion(cloud, PrivacyNotice::Use::Chat));
    Ai::Endpoint other = cloud;
    other.provider = "openai";
    other.address = "https://api.openai.com/v1";
    PrivacyNotice::rememberYes(other, PrivacyNotice::Use::Chat);
    CHECK(!PrivacyNotice::needsQuestion(other, PrivacyNotice::Use::Chat));
    CHECK(!PrivacyNotice::needsQuestion(other, PrivacyNotice::Use::Subtitles));
    CHECK(PrivacyNotice::needsQuestion(cloud, PrivacyNotice::Use::Chat)); // per provider
    // A chat yes from before this version ("provider|host") still counts
    QSettings().setValue(PrivacyNotice::kAcceptedKey, QStringList{"claude|api.anthropic.com"});
    CHECK(!PrivacyNotice::needsQuestion(cloud, PrivacyNotice::Use::Chat));
    QSettings().remove(PrivacyNotice::kAcceptedKey);
}

void testNoQuestion()
{
    QSettings().remove(PrivacyNotice::kAcceptedKey);
    Ai::Endpoint local;
    local.provider = "ollama";
    local.address = "http://localhost:11434/v1";
    CHECK(PrivacyNotice::confirmSend(nullptr, local, PrivacyNotice::Use::Chat, true)); // no dialog: nothing leaves
    CHECK(PrivacyNotice::confirmSend(nullptr, local, PrivacyNotice::Use::Subtitles, true));
    Ai::Endpoint cloud;
    cloud.provider = "claude";
    cloud.address = "https://api.anthropic.com";
    QSettings().setValue(PrivacyNotice::kAcceptedKey, QStringList{"claude|api.anthropic.com"});
    CHECK(PrivacyNotice::confirmSend(nullptr, cloud, PrivacyNotice::Use::Subtitles, true)); // confirmed before
    QSettings().remove(PrivacyNotice::kAcceptedKey);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("privacy_notice");
    I18n::install("de");
    testHostsNamed();
    testEnglishComplete();
    testScope();
    testNoQuestion();
    return Check::result();
}
