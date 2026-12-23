// SPDX-License-Identifier: AGPL-3.0-only
#include "app/RulePacksDialog.h"

#include "app/Theme.h"
#include "core/I18n.h"
#include "ui/touch/Touch.h"

#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QVBoxLayout>

RulePacksDialog::RulePacksDialog(QWidget* parent) : QDialog(parent)
{
    setWindowTitle(T("Regelpakete für die KI"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 10);
    const auto label = [layout](const char* name) {
        auto* l = new QLabel;
        l->setObjectName(name);
        l->setWordWrap(true);
        l->setTextFormat(Qt::PlainText); // names and texts from files
        layout->addWidget(l);
        return l;
    };
    label("packs_hint")->setText(T("Ein Paket sagt der KI, wie Videos aussehen sollen. Dein Auftrag und deine eigenen Regeln gehen vor."));
    m_list = new QListWidget;
    m_list->setObjectName("packs_list");
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_list->setMinimumSize(180, 120);
    // The theme's boxes are near black on the list's ground and its selected row keeps the dark text of a filled one
    m_list->setStyleSheet(QString("QListWidget::item:selected { color: %1; }"
                                  "QListWidget::indicator { width: 12px; height: 12px; border: 1px solid %2; border-radius: 2px; }"
                                  "QListWidget::indicator:checked { background: %3; border-color: %3; }")
                              .arg(Theme::text.name(), Theme::textDim.name(), Theme::primary.name()));
    layout->addWidget(m_list, 2);
    m_used = label("packs_used");
    m_used->setStyleSheet(QString("color: %1").arg(Theme::textDim.name()));
    layout->addSpacing(6);

    m_title = label("packs_title");
    QFont bold = m_title->font();
    bold.setBold(true);
    m_title->setFont(bold);
    m_about = label("packs_about");
    m_hidden = label("packs_hidden");
    m_hidden->setStyleSheet(QString("color: %1").arg(Theme::warning.name()));
    m_text = new QPlainTextEdit;
    m_text->setObjectName("packs_text");
    m_text->setReadOnly(true);
    m_text->setTabChangesFocus(true);
    m_text->setMinimumSize(180, 120);
    layout->addWidget(m_text, 3);

    const auto button = [this](const QString& text, const char* name, void (RulePacksDialog::*slot)()) {
        auto* b = new QPushButton(text);
        b->setObjectName(name);
        b->setAutoDefault(false);
        connect(b, &QPushButton::clicked, this, slot);
        return b;
    };
    auto* decide = new QHBoxLayout;
    decide->addWidget(m_take = button(T("Übernehmen"), "packs_take", &RulePacksDialog::takeOver));
    decide->addWidget(m_drop = button(T("Verwerfen"), "packs_drop", &RulePacksDialog::endPreview));
    decide->addWidget(m_export = button(T("Exportieren…"), "packs_export", &RulePacksDialog::exportCurrent));
    decide->addWidget(m_remove = button(T("Entfernen"), "packs_remove", &RulePacksDialog::removeCurrent));
    decide->addStretch(1);
    layout->addLayout(decide);
    m_message = label("packs_message");
    m_message->setStyleSheet(QString("color: %1").arg(Theme::warning.name()));
    m_message->hide();

    auto* bottom = new QHBoxLayout;
    m_import = new QPushButton(T("Aus Datei laden…"));
    m_import->setObjectName("packs_import");
    m_import->setAutoDefault(false);
    connect(m_import, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getOpenFileName(this, T("Regelpaket laden"), {}, T("Textdateien") + " (*.md *.txt)");
        if (!path.isEmpty()) preview(path);
    });
    bottom->addWidget(m_import);
    bottom->addStretch(1);
    auto* box = new QDialogButtonBox(QDialogButtonBox::Close);
    box->button(QDialogButtonBox::Close)->setText(T("Schließen"));
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
    bottom->addWidget(box);
    layout->addLayout(bottom);

    connect(m_list, &QListWidget::currentItemChanged, this, [this] {
        m_new.reset();
        showCurrent();
    });
    connect(m_list, &QListWidget::itemChanged, this, &RulePacksDialog::toggled);
    fill();
    resize(520, 620);
    Touch::narrowForPhone(this, 310);
}

std::optional<RulePacks::Pack> RulePacksDialog::current() const
{
    const int row = m_list->currentRow();
    if (row < 0 || row >= m_packs.size()) return {};
    return m_packs[row];
}

void RulePacksDialog::fill(const QString& select)
{
    const auto before = current();
    const QString wanted = !select.isEmpty() ? select : before ? before->id : QString();
    m_packs = RulePacks::all();
    qsizetype used = 0;
    {
        const QSignalBlocker block(m_list);
        m_list->clear();
        int row = 0;
        for (int i = 0; i < m_packs.size(); ++i) {
            const RulePacks::Pack& p = m_packs[i];
            const QString line = p.author.isEmpty() ? p.name : p.name + " · " + p.author;
            auto* item = new QListWidgetItem(RulePacks::shown(line), m_list);
            item->setToolTip(RulePacks::shown(p.description).toHtmlEscaped());
            item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
            item->setCheckState(p.on ? Qt::Checked : Qt::Unchecked);
            if (p.on) used += p.text.size();
            if (p.id == wanted) row = i;
        }
        m_list->setCurrentRow(row);
    }
    m_used->setText(used == 0 ? T("Kein Paket ist an.")
                              : T("An: %1 von %2 Zeichen").arg(QLocale().toString(used), QLocale().toString(RulePacks::kMaxActive)));
    showCurrent();
}

void RulePacksDialog::showCurrent()
{
    const std::optional<RulePacks::Pack> p = m_new ? m_new : current();
    m_title->setText(!p ? QString() : m_new ? T("Neu: %1").arg(RulePacks::shown(p->name)) : RulePacks::shown(p->name));
    QStringList about;
    if (p && !p->description.isEmpty()) about << RulePacks::shown(p->description);
    if (p && !p->builtin && !p->author.isEmpty()) about << T("Von: %1").arg(RulePacks::shown(p->author));
    m_about->setText(about.join('\n'));
    m_about->setVisible(!about.isEmpty());
    const int hidden = p ? RulePacks::hiddenCharacters(p->name + p->description + p->author + p->text) : 0;
    m_hidden->setText(T("Achtung, unsichtbare Zeichen: %1. Sie stehen unten als ‹U+…›.").arg(hidden));
    m_hidden->setVisible(hidden > 0);
    m_text->setPlainText(p ? RulePacks::shown(p->text) : QString());
    m_take->setVisible(m_new.has_value());
    m_drop->setVisible(m_new.has_value());
    m_export->setVisible(p && !m_new);
    m_remove->setVisible(p && !m_new && !p->builtin);
}

void RulePacksDialog::say(const QString& text)
{
    m_message->setText(text);
    m_message->setVisible(!text.isEmpty());
}

void RulePacksDialog::toggled(QListWidgetItem* item)
{
    const int row = m_list->row(item);
    if (row < 0 || row >= m_packs.size()) return;
    const RulePacks::Pack p = m_packs[row];
    const bool on = item->checkState() == Qt::Checked;
    if (on == p.on) return;
    // What is switched on is what was shown: a file changed since then is shown anew instead
    QString problem, code;
    if (!RulePacks::setOn(p.id, on, nullptr, &code, &p))
        problem = code == "CHANGED"     ? T("Die Datei hat sich geändert. Schau sie dir noch einmal an.")
                  : code == "NOT_FOUND" ? T("Das Paket ist nicht mehr da.")
                  : code == "WRITE"     ? T("Die Einstellung lässt sich nicht speichern.")
                                        : T("Das passt nicht mehr dazu: Zusammen gehen höchstens %1 Zeichen. Schalte zuerst ein anderes Paket aus.")
                                              .arg(QLocale().toString(RulePacks::kMaxActive));
    m_new.reset();
    fill(p.id);
    say(problem);
}

bool RulePacksDialog::preview(const QString& path)
{
    say({});
    QFile f(path);
    QString code;
    std::optional<RulePacks::Pack> p;
    if (f.open(QIODevice::ReadOnly)) p = RulePacks::parse(f.read(1024 * 1024), QFileInfo(path).completeBaseName(), nullptr, &code);
    if (!p) {
        say(code == "TOO_LONG" ? T("Das Paket ist zu lang: höchstens %1 Zeichen.").arg(QLocale().toString(RulePacks::kMaxText))
            : code == "EMPTY"  ? T("In der Datei stehen keine Regeln.")
                               : T("Die Datei lässt sich nicht als Text lesen."));
        return false;
    }
    m_new = p;
    showCurrent();
    m_take->setFocus();
    return true;
}

void RulePacksDialog::takeOver()
{
    if (!m_new) return;
    QString err;
    const QString id = RulePacks::install(*m_new, &err);
    if (id.isEmpty()) return say(err);
    m_new.reset();
    fill(id);
    say({});
}

void RulePacksDialog::endPreview()
{
    m_new.reset();
    say({});
    showCurrent();
}

void RulePacksDialog::removeCurrent()
{
    const auto p = current();
    if (!p || p->builtin) return;
    if (QMessageBox::question(this, T("Regelpaket entfernen"), T("„%1“ entfernen?").arg(RulePacks::shown(p->name))) != QMessageBox::Yes) return;
    QString err;
    const bool ok = RulePacks::remove(p->id, &err);
    fill();
    say(ok ? QString() : err);
}

void RulePacksDialog::exportCurrent()
{
    const auto p = current();
    if (!p) return;
    const QString path = QFileDialog::getSaveFileName(this, T("Regelpaket speichern"),
                                                      QDir::home().filePath(p->id.section('/', 1) + ".md"), T("Textdateien") + " (*.md)");
    if (path.isEmpty()) return;
    QSaveFile f(path);
    const QByteArray data = RulePacks::toFile(*p).toUtf8();
    const bool ok = f.open(QIODevice::WriteOnly) && f.write(data) == data.size() && f.commit();
    say(ok ? QString() : T("Speichern hat nicht geklappt: %1").arg(f.errorString()));
}
