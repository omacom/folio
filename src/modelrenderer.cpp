#include "modelrenderer.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QPointer>

ModelRenderer::ModelRenderer(QObject *parent) : QObject(parent) {
    m_process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    connect(&m_process, &QProcess::readyReadStandardOutput, this, [this] {
        while (m_process.canReadLine())
            answered(m_process.readLine().trimmed() == "ok");
    });
    // Crashed, or it couldn't start.
    connect(&m_process, &QProcess::finished, this, [this] { answered(false); });
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            answered(false);
    });
}

ModelRenderer::~ModelRenderer() {
    stop();
    if (m_memory >= 0)
        ::close(m_memory);
}

ModelRenderer *ModelRenderer::instance() {
    static QPointer<ModelRenderer> shared;
    if (!shared)
        shared = new ModelRenderer(qApp);
    return shared;
}

QString ModelRenderer::program() {
#ifdef FOLIO_MODEL_RENDERER
    // Beside a Folio run from its build folder, or where it's installed.
    const QString built = QCoreApplication::applicationDirPath() + "/folio-model-renderer";
    return QFileInfo(built).isExecutable() ? built : QStringLiteral(FOLIO_MODEL_RENDERER);
#else
    // Built without F3D: none, even if another Folio's is still around.
    return {};
#endif
}

bool ModelRenderer::start() {
    if (m_process.state() != QProcess::NotRunning)
        return true;
    const QString renderer = program();
    if (renderer.isEmpty())
        return false;
    if (m_memory < 0)
        m_memory = ::memfd_create("folio-model", MFD_CLOEXEC);
    if (m_memory < 0)
        return false;
    // Handed to this program only, not to others Folio starts.
    m_process.setChildProcessModifier([memory = m_memory] { ::fcntl(memory, F_SETFD, 0); });
    m_process.start(renderer, {QString::number(m_memory)});
    return m_process.state() != QProcess::NotRunning;
}

void ModelRenderer::stop() {
    const QSignalBlocker quiet(m_process);
    if (m_process.state() != QProcess::NotRunning) {
        m_process.kill();
        m_process.waitForFinished(1000);
    }
    m_process.readAllStandardOutput();
}

void ModelRenderer::draw(const Job &job, Done done) {
    m_next = Request{job, std::move(done)};
    if (m_current && m_current->job.path != job.path) {
        // Stepped to another file while this one is still being read, which
        // can take minutes; starting over takes a fifth of a second.
        stop();
        m_current.reset();
    }
    if (!m_current)
        send();
}

void ModelRenderer::send() {
    if (!m_next)
        return;
    m_current = std::move(m_next);
    m_next.reset();
    if (!start()) {
        answered(false);
        return;
    }
    const Job &job = m_current->job;
    QByteArray line;
    for (const double n : {double(job.size.width()), double(job.size.height()),
                           double(job.background.redF()), double(job.background.greenF()), double(job.background.blueF()),
                           job.orbit.turn, job.orbit.tilt, job.orbit.distance,
                           job.orbit.pan[0], job.orbit.pan[1], job.orbit.pan[2]})
        line += QByteArray::number(n, 'g', 12) + ' ';
    m_process.write(line + QFile::encodeName(job.path).toPercentEncoding("/") + '\n');
}

void ModelRenderer::answered(bool drawn) {
    if (!m_current)
        return;
    const Request request = std::move(*m_current);
    m_current.reset();
    QImage image;
    if (drawn) {
        const QSize size = request.job.size;
        const size_t bytes = size_t(size.width()) * size_t(size.height()) * 4;
        struct stat info;
        if (::fstat(m_memory, &info) == 0 && size_t(info.st_size) >= bytes) {
            void *at = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, m_memory, 0);
            if (at != MAP_FAILED) {
                // Copied, as the next picture is drawn over it.
                image = QImage(static_cast<const uchar *>(at), size.width(), size.height(),
                               size.width() * 4, QImage::Format_RGBX8888).copy();
                ::munmap(at, bytes);
            }
        }
    }
    request.done(image);
    if (!m_current)
        send();
}
