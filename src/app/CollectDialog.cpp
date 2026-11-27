// SPDX-License-Identifier: AGPL-3.0-only
#include "app/CollectDialog.h"

#include "core/I18n.h"

#include <QApplication>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QPointer>
#include <QRadioButton>
#include <QSettings>
#include <QStorageInfo>
#include <QThreadPool>
#include <QTimer>
#include <QVBoxLayout>

#include <array>
#include <memory>

CollectDialog::CollectDialog(const ProjectData& data, const QString& name, const QString& dir, QWidget* parent)
    : QDialog(parent), m_name(name)
{
    setWindowTitle(T("Projekt mit Medien sammeln"));
    QSettings settings;
    auto* root = new QVBoxLayout(this);
    auto* intro = new QLabel(T("Kopiert das Projekt und alle Dateien, die es benutzt, in einen neuen Ordner. Der Ordner "
                               "lässt sich auf einem anderen Computer öffnen (Linux, Windows, macOS). Proxys und Caches "
                               "kommen nicht mit, sie entstehen dort neu."));
    intro->setWordWrap(true);
    root->addWidget(intro);

    m_used = new QRadioButton(T("Nur was die Timelines benutzen"));
    m_used->setObjectName("collect_used");
    m_all = new QRadioButton(T("Alles im Medienpool"));
    m_all->setObjectName("collect_all");
    (settings.value("collect/all", false).toBool() ? m_all : m_used)->setChecked(true);
    root->addWidget(m_used);
    root->addWidget(m_all);
    // The limit as the sizes are shown (QLocale: KiB, MiB, GiB)
    m_zip = new QCheckBox(T("Als ZIP-Datei (höchstens %1)").arg(QLocale().formattedDataSize(qint64(4) << 30, 0)));
    m_zip->setObjectName("collect_zip");
    m_zip->setChecked(settings.value("collect/zip", false).toBool());
    root->addWidget(m_zip);

    auto* row = new QHBoxLayout;
    row->addWidget(new QLabel(T("Ziel:")));
    m_path = new QLineEdit;
    m_path->setObjectName("path");
    m_path->setMinimumWidth(380);
    const QString base = settings.value("collect/dir", dir).toString();
    m_path->setText(QDir(base.isEmpty() ? QDir::homePath() : base).filePath(name));
    row->addWidget(m_path, 1);
    auto* browseButton = new QPushButton(T("Durchsuchen…"));
    row->addWidget(browseButton);
    root->addLayout(row);

    m_size = new QLabel;
    m_size->setObjectName("collect_size");
    m_size->setWordWrap(true);
    root->addWidget(m_size);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    m_ok = buttons->button(QDialogButtonBox::Ok);
    m_ok->setText(T("Sammeln"));
    root->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &CollectDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(browseButton, &QPushButton::clicked, this, &CollectDialog::browse);
    // Typing waits a moment before the place is looked at; until then (and until that answer) Collect stays off
    m_typing = new QTimer(this);
    m_typing->setSingleShot(true);
    m_typing->setInterval(250);
    connect(m_typing, &QTimer::timeout, this, &CollectDialog::checkTarget);
    connect(m_used, &QRadioButton::toggled, this, &CollectDialog::refresh);
    connect(m_zip, &QCheckBox::toggled, this, &CollectDialog::checkTarget); // the ZIP's free name differs
    connect(m_path, &QLineEdit::textChanged, this, [this] {
        ++m_targetGeneration; // an answer on its way is for the old text
        m_target.reset();
        refresh();
        m_typing->start();
    });
    refresh();
    startPlans(data);
    checkTarget();
}

QString CollectDialog::path() const
{
    QString p = QDir::cleanPath(m_path->text().trimmed());
    if (m_zip->isChecked() && QFileInfo(p).suffix().compare("zip", Qt::CaseInsensitive) != 0) p += ".zip";
    return p;
}

ProjectCollect::Options CollectDialog::options() const
{
    ProjectCollect::Options o;
    o.allPool = m_all->isChecked();
    o.zip = m_zip->isChecked();
    return o;
}

void CollectDialog::startPlans(const ProjectData& data)
{
    // Both plans at once (they differ only in the unused pool items): toggling the choice needs no second walk
    QThreadPool::globalInstance()->start([guard = QPointer<CollectDialog>(this), data] {
        ProjectCollect::Options used, all;
        all.allPool = true;
        auto plans = std::make_shared<std::array<ProjectCollect::Plan, 2>>(
            std::array<ProjectCollect::Plan, 2>{ProjectCollect::plan(data, used), ProjectCollect::plan(data, all)});
        QMetaObject::invokeMethod(qApp, [guard, plans] {
            if (!guard) return; // the dialog closed meanwhile
            guard->m_plans[0] = std::move((*plans)[0]);
            guard->m_plans[1] = std::move((*plans)[1]);
            guard->refresh(); // the free space is compared with the size
        }, Qt::QueuedConnection);
    });
}

void CollectDialog::checkTarget()
{
    // The place the name points at (does it exist, how much room is there) off the GUI thread: a network drive or a
    // sleeping disk can take seconds. Each check has a number; an answer for an older text is dropped.
    const int generation = ++m_targetGeneration;
    const QString target = path();
    const bool zip = options().zip;
    m_target.reset();
    refresh();
    if (target.isEmpty() || !QFileInfo(target).isAbsolute()) return;
    QThreadPool::globalInstance()->start([guard = QPointer<CollectDialog>(this), generation, target, zip] {
        Target t;
        t.path = target;
        t.zip = zip;
        // The free space of the nearest folder that exists
        QString existing = QFileInfo(target).absolutePath();
        while (!existing.isEmpty() && !QFileInfo(existing).isDir() && QFileInfo(existing).absolutePath() != existing)
            existing = QFileInfo(existing).absolutePath();
        const QStorageInfo disk(existing);
        t.free = disk.isValid() ? disk.bytesAvailable() : -1;
        t.where = ProjectCollect::target(target, zip);
        QMetaObject::invokeMethod(qApp, [guard, generation, t] {
            if (!guard || generation != guard->m_targetGeneration) return; // closed, or the text changed since
            guard->m_target = t;
            guard->refresh();
        }, Qt::QueuedConnection);
    });
}

void CollectDialog::refresh()
{
    const QLocale locale;
    const std::optional<ProjectCollect::Plan>& known = m_plans[options().allPool ? 1 : 0];
    const QString target = path();
    if (!known) {
        m_size->setText(T("Dateien werden gezählt…"));
        m_ok->setEnabled(false);
        return;
    }
    const ProjectCollect::Plan& plan = *known;
    QStringList lines{T("%1 Dateien, %2").arg(plan.items.size()).arg(locale.formattedDataSize(plan.bytes))};
    bool ok = !target.isEmpty() && QFileInfo(target).isAbsolute();
    // Free space and taken names: only from the check of this very text and choice (else still being looked at)
    const bool checked = m_target && m_target->path == target && m_target->zip == options().zip;
    if (ok && !checked) ok = false;
    if (checked && m_target->free >= 0 && m_target->free < plan.bytes + (16 << 20)) {
        lines << T("Nicht genug Platz: frei sind %1.").arg(locale.formattedDataSize(m_target->free));
        ok = false;
    }
    if (QString code; options().zip && !ProjectCollect::fitsZip(plan.bytes, plan.items.size(), &code)) {
        lines << (code == QLatin1String("TOO_MANY_FILES")
                      ? T("Zu viele Dateien für eine ZIP-Datei (höchstens 65534) – bitte in einen Ordner sammeln.")
                      : T("Zu groß für eine ZIP-Datei – bitte in einen Ordner sammeln."));
        ok = false;
    }
    if (checked) {
        // Where it really goes and why that is another name: what is there already, said as it is
        const ProjectCollect::Target& where = m_target->where;
        const QString final = QFileInfo(where.path).fileName();
        if (!where.notWritable.isEmpty()) {
            lines << T("In %1 lässt sich nichts anlegen (keine Schreibrechte?).").arg(QDir::toNativeSeparators(where.notWritable));
            ok = false;
        }
        if (where.renamed && where.taken.isEmpty())
            lines << T("Zeichen, die Windows im Namen nicht erlaubt, werden ersetzt: %1").arg(final);
        if (!where.taken.isEmpty()) {
            const QString taken = QFileInfo(where.taken).fileName();
            if (!options().zip) lines << T("%1 gibt es schon: der neue Ordner heißt %2.").arg(taken, final);
            else if (QFileInfo(where.taken).isDir())
                lines << T("Daneben gibt es schon einen Ordner %1 (so heißt der Ordner in der ZIP-Datei): die ZIP-Datei "
                           "heißt %2.").arg(taken, final);
            else lines << T("%1 gibt es schon: die ZIP-Datei heißt %2.").arg(taken, final);
        }
    }
    if (!plan.missing.isEmpty()) lines << T("%1 Dateien fehlen (offline) und kommen nicht mit.").arg(plan.missing.size());
    if (plan.poolLeftOut > 0 && !options().allPool)
        lines << T("%1 unbenutzte Dateien im Medienpool bleiben weg.").arg(plan.poolLeftOut);
    if (!plan.fonts.isEmpty())
        lines << T("Schriften (dort installieren, falls sie fehlen): %1").arg(plan.fonts.join(", "));
    m_size->setText(lines.join("\n"));
    m_ok->setEnabled(ok);
    fitHeight();
}

void CollectDialog::fitHeight()
{
    // The size text grows from one line to several once counted: the window grows with it (never shrinks while
    // shown, no jumping), else the intro is cut off and the text runs into the target row
    QLayout* l = layout();
    if (!l || !isVisible()) return; // before it is shown, Qt sizes it from the layout itself
    l->activate();
    const int want = l->hasHeightForWidth() ? l->totalHeightForWidth(width()) : l->totalSizeHint().height();
    if (want > height()) resize(width(), want);
}

void CollectDialog::browse()
{
    const QString start = QFileInfo(path()).absolutePath();
    const QString dir = QFileDialog::getExistingDirectory(this, T("Ordner, in den gesammelt wird"), start);
    if (dir.isEmpty()) return;
    m_path->setText(QDir(dir).filePath(QFileInfo(m_path->text().trimmed()).fileName().isEmpty()
                                           ? m_name
                                           : QFileInfo(m_path->text().trimmed()).fileName()));
}

void CollectDialog::accept()
{
    QSettings settings;
    settings.setValue("collect/dir", QFileInfo(path()).absolutePath());
    settings.setValue("collect/all", m_all->isChecked());
    settings.setValue("collect/zip", m_zip->isChecked());
    QDialog::accept();
}
