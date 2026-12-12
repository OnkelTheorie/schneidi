// SPDX-License-Identifier: AGPL-3.0-only
// Camera raw photos (DNG) as a built-in Qt image format: everything that reads pictures through QImageReader (import,
// preview, export, thumbnails, command line) reads them developed by engine/RawDevelop, without a special case there.
// Readers ask for it by its own name (engine/StillFormat.h). Linked in through Q_IMPORT_PLUGIN in MediaProbe.cpp. Only files named .dng: other TIFFs stay with Qt's own plugin.
#define QT_STATICPLUGIN

#include "engine/DngMeta.h"
#include "engine/RawDevelop.h"
#include "engine/StillFormat.h"

#include <QFile>
#include <QImageIOHandler>
#include <QImageIOPlugin>
#include <QVariant>

#include <optional>

namespace {

class DngHandler : public QImageIOHandler {
public:
    bool canRead() const override
    {
        if (m_done || !size().isValid()) return false;
        setFormat(StillFormat::kDng);
        return true;
    }

    // The picture comes out upright: no ImageTransformation option, so nobody turns it a second time
    bool supportsOption(ImageOption o) const override { return o == Size || o == ScaledSize || o == Quality; }

    QVariant option(ImageOption o) const override
    {
        if (o == Size) return size();
        if (o == ScaledSize) return m_scaled;
        if (o == Quality) return m_quality;
        return {};
    }

    void setOption(ImageOption o, const QVariant& v) override
    {
        if (o == ScaledSize) m_scaled = v.toSize();
        else if (o == Quality) m_quality = v.toInt();
    }

    bool read(QImage* image) override
    {
        if (m_done || !size().isValid()) return false;
        m_done = true;
        // Speed before fidelity (QImageReader::setQuality below 50, as with JPEG: thumbnails of a folder): the camera's
        // own small picture when it is large enough
        *image = {};
        if (m_quality >= 0 && m_quality < 50 && !m_scaled.isEmpty()) {
            const QImage p = fromMemory() ? DngMeta::previewImageFromMemory(m_bytes, *m_info, m_scaled)
                                          : DngMeta::previewImage(path(), *m_info, m_scaled);
            if (p.width() >= m_scaled.width() - 1 && p.height() >= m_scaled.height() - 1) *image = p;
        }
        if (image->isNull()) {
            RawDevelop::Options opt;
            opt.maxSize = m_scaled;
            *image = (fromMemory() ? RawDevelop::developFromMemory(m_bytes, *m_info, opt)
                                   : RawDevelop::develop(path(), *m_info, opt)).image;
        }
        if (image->isNull()) return false;
        if (m_scaled.isValid() && !m_scaled.isEmpty() && image->size() != m_scaled)
            *image = image->scaled(m_scaled, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        return true;
    }

private:
    QString path() const
    {
        const auto* f = qobject_cast<const QFile*>(device());
        return f ? f->fileName() : QString();
    }
    bool fromMemory() const { return !m_bytes.isEmpty(); }

    // Upright size from the header, invalid if this is no DNG we get a picture from
    QSize size() const
    {
        if (!m_looked && device()) {
            m_looked = true;
            if (!path().isEmpty()) {
                m_info = DngMeta::read(path());
            } else {
                const qint64 pos = device()->pos();
                m_bytes = device()->readAll();
                if (!device()->isSequential()) device()->seek(pos);
                m_info = DngMeta::readFromMemory(m_bytes);
            }
            if (m_info) m_size = RawDevelop::pictureSize(*m_info);
        }
        return m_size;
    }

    bool m_done = false; // one picture per file: a second read() gives none, as with Qt's own formats
    mutable bool m_looked = false;
    mutable std::optional<DngMeta::Info> m_info;
    mutable QByteArray m_bytes; // device is no file
    mutable QSize m_size;
    QSize m_scaled;
    int m_quality = -1;
};

} // namespace

class DngImagePlugin : public QImageIOPlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QImageIOHandlerFactoryInterface_iid FILE "DngImagePlugin.json")
public:
    Capabilities capabilities(QIODevice*, const QByteArray& format) const override
    {
        return format == "dng" || format == StillFormat::kDng ? CanRead : Capabilities();
    }
    QImageIOHandler* create(QIODevice* device, const QByteArray& format) const override
    {
        auto* h = new DngHandler;
        h->setDevice(device);
        h->setFormat(format);
        return h;
    }
};

#include "DngImagePlugin.moc"
