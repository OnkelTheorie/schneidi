// SPDX-License-Identifier: AGPL-3.0-only
#include "app/PrivacyNotice.h"

#include "app/AiProvider.h"
#include "core/I18n.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QStringList>
#include <QTextBrowser>
#include <QUrl>
#include <QVBoxLayout>

namespace PrivacyNotice {

namespace {

constexpr const char* kOnline = "https://github.com/OnkelTheorie/schneidi/blob/main/PRIVACY.md";

QString esc(const QString& s) { return s.toHtmlEscaped(); }

QString section(const QString& title, const QStringList& items)
{
    QString out = "<h3>" + esc(title) + "</h3><ul>";
    for (const QString& i : items) out += "<li>" + i + "</li>";
    return out + "</ul>";
}

// The cloud providers of the AI presets with their host: "Claude (Anthropic) – api.anthropic.com"
QString cloudProviders()
{
    QStringList names;
    for (const Ai::Preset& p : Ai::presets())
        if (!p.address.isEmpty() && !Ai::isLocal(p.address))
            names << esc(T(p.name)) + " (" + esc(QUrl(p.address).host()) + ")";
    return names.join(", ");
}

} // namespace

QString html()
{
    QString h = "<h2>" + esc(T("Datenschutz in schneidi")) + "</h2>";
    h += "<p>" + esc(T("schneidi hat keinen eigenen Server, keine Konten, keine Werbung und keine Nutzungsstatistik. "
                       "Deine Videos, Projekte und Aufnahmen bleiben auf deinem Rechner. Diese Seite listet alles, "
                       "was schneidi überhaupt ins Netz schickt – und nur dann, wenn du es auslöst oder eingeschaltet "
                       "lässt. Was immer lokal bleibt, steht ganz unten.")) + "</p>";

    h += section(T("KI-Chat und KI-Funktionen (nur wenn du einen Anbieter einrichtest)"),
                 {esc(T("Mit einem Cloud-Anbieter gehen deine Nachrichten und das, was die KI für ihre Arbeit "
                        "braucht, an diesen Anbieter: Inhalt des Projekts (Clips, Dateinamen, Titel, Untertitel), "
                        "Ergebnisse ihrer Werkzeuge, Transkripte und Standbilder aus deinen Videos. Beim Übersetzen "
                        "von Untertiteln gehen deren Texte hin.")),
                  esc(T("Anbieter zur Auswahl: %1, oder eine eigene Adresse.")).arg(cloudProviders()),
                  esc(T("Du nutzt dafür deinen eigenen Schlüssel und deinen eigenen Vertrag mit dem Anbieter; er "
                        "verarbeitet die Daten nach seinen Regeln. schneidi selbst bekommt nichts davon.")),
                  esc(T("Bevor zum ersten Mal Daten an einen Cloud-Anbieter gehen, fragt schneidi nach (für den Chat "
                        "und für Untertitel getrennt). „Verbindung testen“ und „Modelle laden“ in den Einstellungen "
                        "schicken nur deinen Schlüssel und ein Testwort. Mit einem lokalen Server (z. B. Ollama auf "
                        "diesem Rechner) verlässt nichts den Rechner.")),
                  esc(T("Dein Schlüssel liegt im Schlüsselbund des Systems (sonst in den Einstellungen) und geht nur "
                        "an den gewählten Anbieter.")),
                  esc(T("Der Chat selbst bleibt nur im Speicher und wird nicht gespeichert."))});

    h += section(T("Updates"),
                 {esc(T("Höchstens einmal am Tag fragt schneidi GitHub (api.github.com) nach der neuesten Version. "
                        "Mitgeschickt wird nur die Versionsnummer. Abschalten: Einstellungen › Allgemein › Updates."))});

    h += section(T("Erweiterungen und Modelle (nur wenn du sie installierst)"),
                 {esc(T("Spracherkennung, Stimmen, Encoder, Gesichtererkennung und das Freistellen werden auf deinen "
                        "Wunsch heruntergeladen: von GitHub (github.com, raw.githubusercontent.com, "
                        "media.githubusercontent.com) und Hugging Face (huggingface.co); ONNX Runtime ersatzweise von "
                        "NuGet (api.nuget.org), wenn GitHub nicht antwortet. Dabei sehen diese Seiten wie bei jedem "
                        "Download deine IP-Adresse."))});

    h += section(T("Wenn KIs oder andere Geräte schneidi steuern"),
                 {esc(T("Programme wie Claude Code steuern schneidi über die Befehlszeile oder MCP. Was dabei an deren "
                        "Anbieter geht, entscheidet das jeweilige Programm, nicht schneidi.")),
                  esc(T("„schneidi-cli serve“ öffnet einen Server, den du selbst startest. Nur auf diesem Rechner "
                        "erreichbar, können ihn Programme hier ohne Schlüssel nutzen; von anderen Geräten aus kommt nur "
                        "hinein, wer den Schlüssel (Token) hat. Mit seinem Befehl „upload“ lädt er Dateien von "
                        "Adressen, die ihm ein verbundenes Programm nennt."))});

    h += section(T("Bleibt auf deinem Rechner (außer du gibst es selbst einer Cloud-KI, siehe oben)"),
                 {esc(T("Deine Videos, Bilder und Tonaufnahmen – schneidi lädt nichts davon irgendwo hoch")),
                  esc(T("Projekte, Timelines, Sicherungen und die automatische Sicherung")),
                  esc(T("Schnitt, Vorschau, Export, Farbe, Ton und Effekte – gerechnet wird auf deinem Rechner")),
                  esc(T("Proxys, Render-Cache, Wellenformen und Vorschaubilder")),
                  esc(T("Spracherkennung (Whisper) und Transkripte, Stimmen (Piper), Gesichter- und "
                        "Geräuscherkennung, Freistellen – alles läuft lokal")),
                  esc(T("Materialindex, Beschreibungen und Schlagwörter deiner Aufnahmen, Takt- und Szenenanalyse")),
                  esc(T("Brand Kit, Vorlagen, Tastenkürzel und alle Einstellungen")),
                  esc(T("Regeln und Notizen für KIs und dein gelernter Stil (gespeichert lokal; im KI-Chat gehen sie als Anweisung mit)")),
                  esc(T("Protokolle und Absturzberichte: nur lokal gespeichert; senden musst du sie selbst (z. B. als "
                        "Anhang an eine Fehlermeldung)")),
                  esc(T("„Fehler melden“ öffnet nur eine vorausgefüllte Seite im Browser; abgeschickt wird erst, wenn "
                        "du es dort tust"))});

    h += "<p>" + esc(T("schneidi ist Open Source: jede dieser Verbindungen lässt sich im Quellcode nachprüfen.")) + " ";
    h += "<a href=\"" + QString(kOnline) + "\">" + esc(T("Diese Seite auf GitHub")) + "</a></p>";
    return h;
}

void show(QWidget* parent)
{
    QDialog dialog(parent);
    dialog.setObjectName("privacy_notice");
    dialog.setWindowTitle(T("Datenschutz"));
    auto* lay = new QVBoxLayout(&dialog);
    auto* text = new QTextBrowser(&dialog);
    text->setOpenExternalLinks(true);
    text->setHtml(html());
    lay->addWidget(text);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    buttons->button(QDialogButtonBox::Close)->setText(T("Schließen"));
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    lay->addWidget(buttons);
    dialog.resize(640, 620);
    dialog.exec();
}

namespace {
QString acceptedEntry(const Ai::Endpoint& e, Use use)
{
    const QString chat = e.provider + "|" + QUrl(e.address).host();
    return use == Use::Chat ? chat : "subtitles|" + chat;
}
} // namespace

bool needsQuestion(const Ai::Endpoint& e, Use use)
{
    if (Ai::isLocal(e.address)) return false;
    const QStringList known = QSettings().value(kAcceptedKey).toStringList();
    if (known.contains(acceptedEntry(e, Use::Chat))) return false; // the chat's yes covers the subtitles too
    return !known.contains(acceptedEntry(e, use));
}

void rememberYes(const Ai::Endpoint& e, Use use)
{
    QStringList known = QSettings().value(kAcceptedKey).toStringList();
    const QString entry = acceptedEntry(e, use);
    if (!known.contains(entry)) known << entry;
    QSettings().setValue(kAcceptedKey, known);
}

bool confirmSend(QWidget* parent, const Ai::Endpoint& e, Use use, bool remember)
{
    if (!needsQuestion(e, use)) return true;
    const QString host = QUrl(e.address).host();
    const QString what =
        use == Use::Chat
            ? T("Mit ihnen geht, was die KI für ihre Arbeit braucht: Inhalt des Projekts (Clips, Dateinamen, Titel, "
                "Untertitel), Ergebnisse ihrer Werkzeuge, Transkripte und Standbilder aus deinen Videos.")
            : T("Zum Übersetzen gehen die Texte dieser Untertitelspur hin.");
    QMessageBox box(QMessageBox::Information, use == Use::Chat ? T("KI-Chat") : T("Untertitel übersetzen"),
                    use == Use::Chat ? T("Deine Nachrichten gehen an %1 (%2).").arg(Ai::presetName(e.provider), host)
                                     : T("Die Untertitel gehen an %1 (%2).").arg(Ai::presetName(e.provider), host),
                    QMessageBox::Ok | QMessageBox::Cancel, parent);
    box.setInformativeText(what + " " +
                           T("Der Anbieter verarbeitet sie nach seinen eigenen Regeln; schneidi selbst bekommt nichts "
                             "davon.\n\nDiese Frage kommt einmal je Anbieter."));
    box.setObjectName("ai_privacy");
    QPushButton* more = box.addButton(T("Datenschutz…"), QMessageBox::HelpRole);
    more->disconnect(); // opens the notice, keeps the question open
    QObject::connect(more, &QPushButton::clicked, &box, [&box] { show(&box); });
    if (box.exec() != QMessageBox::Ok) return false;
    if (remember) rememberYes(e, use);
    return true;
}

} // namespace PrivacyNotice
