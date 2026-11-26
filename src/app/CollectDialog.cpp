// SPDX-License-Identifier: AGPL-3.0-only
#include "app/CollectDialog.h"

#include "core/I18n.h"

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
#include <QRadioButton>
#include <QSettings>
#include <QStorageInfo>
#include <QVBoxLayout>

CollectDialog::CollectDialog(const ProjectData& data, const QString& name, const QString& dir, QWidget* parent)
    : QDialog(parent), m_data(data), m_name(name)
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
    m_zip = new QCheckBox(T("Als ZIP-Datei (höchstens 4 GB)"));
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
    connect(m_used, &QRadioButton::toggled, this, &CollectDialog::update);
    connect(m_zip, &QCheckBox::toggled, this, &CollectDialog::update);
    connect(m_path, &QLineEdit::textChanged, this, &CollectDialog::update);
    update();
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

void CollectDialog::update()
{
    const ProjectCollect::Plan plan = ProjectCollect::plan(m_data, options());
    const QLocale locale;
    QStringList lines{T("%1 Dateien, %2").arg(plan.items.size()).arg(locale.formattedDataSize(plan.bytes))};
    const QString target = path();
    bool ok = !target.isEmpty() && QFileInfo(target).isAbsolute();
    if (ok) {
        // The free space of the nearest folder that exists
        QString existing = QFileInfo(target).absolutePath();
        while (!existing.isEmpty() && !QFileInfo(existing).isDir() && QFileInfo(existing).absolutePath() != existing)
            existing = QFileInfo(existing).absolutePath();
        const QStorageInfo disk(existing);
        if (disk.isValid() && disk.bytesAvailable() >= 0 && disk.bytesAvailable() < plan.bytes + (16 << 20)) {
            lines << T("Nicht genug Platz: frei sind %1.").arg(locale.formattedDataSize(disk.bytesAvailable()));
            ok = false;
        }
    }
    if (QString code; options().zip && !ProjectCollect::fitsZip(plan.bytes, plan.items.size(), &code)) {
        lines << (code == QLatin1String("TOO_MANY_FILES")
                      ? T("Zu viele Dateien für eine ZIP-Datei (höchstens 65534) – bitte in einen Ordner sammeln.")
                      : T("Zu groß für eine ZIP-Datei – bitte in einen Ordner sammeln."));
        ok = false;
    }
    if (!target.isEmpty()
        && (options().zip ? ProjectCollect::freeZipName(target) : ProjectCollect::freeName(target, true)) != target)
        lines << T("%1 gibt es schon: es wird ein neuer Name mit Nummer gewählt.").arg(QFileInfo(target).fileName());
    if (!plan.missing.isEmpty()) lines << T("%1 Dateien fehlen (offline) und kommen nicht mit.").arg(plan.missing.size());
    if (plan.poolLeftOut > 0 && !options().allPool)
        lines << T("%1 unbenutzte Dateien im Medienpool bleiben weg.").arg(plan.poolLeftOut);
    if (!plan.fonts.isEmpty())
        lines << T("Schriften (dort installieren, falls sie fehlen): %1").arg(plan.fonts.join(", "));
    m_size->setText(lines.join("\n"));
    m_ok->setEnabled(ok);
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
