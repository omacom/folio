#pragma once

#include <functional>
#include <optional>

#include <QColor>
#include <QImage>
#include <QObject>
#include <QProcess>
#include <QSize>

#include "orbit.h"

// Has folio-model-renderer draw 3D models, one picture at a time. It's a
// program of its own (see modelrenderer/), so a file that crashes F3D costs
// only its preview, and one still being read is dropped by ending it.
class ModelRenderer : public QObject {
    Q_OBJECT

public:
    struct Job {
        QString path;
        QSize size;
        QColor background;
        Orbit orbit;
    };
    // Given a null picture when the file can't be drawn.
    using Done = std::function<void(const QImage &)>;

    explicit ModelRenderer(QObject *parent = nullptr);
    ~ModelRenderer() override;

    // The one all previews share: F3D takes a moment to start.
    static ModelRenderer *instance();

    // Of the pictures asked for while one is drawn, only the newest is.
    void draw(const Job &job, Done done);

private:
    struct Request {
        Job job;
        Done done;
    };
    static QString program();
    bool start();
    void stop();
    void send();
    void answered(bool drawn);

    QProcess m_process;
    int m_memory = -1;
    std::optional<Request> m_current;
    std::optional<Request> m_next;
};
