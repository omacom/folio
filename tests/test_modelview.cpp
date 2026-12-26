#include "test_helpers.h"

#include <QQmlApplicationEngine>
#include <QQuickStyle>

#include "previewer.h"
#include "theme.h"
#include "thumbnails.h"
#include "translator.h"

#include "orbit.h"

// Turning 3D models in the preview, through the real window and F3D.
class TestModelView : public QObject {
    Q_OBJECT

    // A box 40 × 20 × 10, as an ASCII STL.
    static bool writeBox(const QString &path)
    {
        static const double v[8][3] = {{0, 0, 0}, {40, 0, 0}, {40, 20, 0}, {0, 20, 0}, {0, 0, 10}, {40, 0, 10}, {40, 20, 10}, {0, 20, 10}};
        static const int f[12][3] = {{0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7}, {0, 1, 5}, {0, 5, 4},
                                     {1, 2, 6}, {1, 6, 5}, {2, 3, 7}, {2, 7, 6}, {3, 0, 4}, {3, 4, 7}};
        QByteArray out = "solid box\n";
        for (const auto &t : f) {
            out += "facet normal 0 0 0\nouter loop\n";
            for (const int i : t)
                out += QString("vertex %1 %2 %3\n").arg(v[i][0]).arg(v[i][1]).arg(v[i][2]).toLatin1();
            out += "endloop\nendfacet\n";
        }
        out += "endsolid box\n";
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(out) == out.size();
    }

    struct Preview {
        Translator translator;
        Theme theme;
        Thumbnails thumbnails;
        Previewer previewer;
        QQmlApplicationEngine engine;

        explicit Preview(const QString &path)
        {
            previewer.start(path, false, "name");
            engine.addImageProvider("thumb", new ThumbnailProvider(&thumbnails));
            engine.rootContext()->setContextProperty("translator", &translator);
            engine.rootContext()->setContextProperty("theme", &theme);
            engine.rootContext()->setContextProperty("previewer", &previewer);
            engine.load(QUrl("qrc:/FolioUI/PreviewWindow.qml"));
        }
        QQuickWindow *window() const
        {
            return engine.rootObjects().isEmpty() ? nullptr : qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        }
        // Null once the window has given up on the model.
        QQuickItem *view() const { return window() ? window()->findChild<QQuickItem *>("modelView") : nullptr; }
        int status() const { return view() ? view()->property("status").toInt() : -1; }
    };
    enum { Loading = 1, Ready = 2 };

    // Whether the machine has what F3D needs, so that a preview that fails
    // for any other reason fails its test.
    static bool canDraw()
    {
#ifdef FOLIO_HAS_MODEL_RENDERER
        return QFile::exists("/dev/dri") || qEnvironmentVariableIsSet("FOLIO_TEST_MODELS");
#else
        return false;
#endif
    }

    // Set FOLIO_SHOTS to a folder to look at what's drawn.
    static QImage shot(QQuickWindow *window, const char *name)
    {
        const QImage image = window->grabWindow();
        if (const QString to = qEnvironmentVariable("FOLIO_SHOTS"); !to.isEmpty())
            image.save(to + '/' + name + ".png");
        return image;
    }

private slots:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QQuickStyle::setStyle("Material");
        qmlRegisterType<KineticScroll>("Folio", 1, 0, "KineticScroll");
        qmlRegisterType<ModelView>("Folio", 1, 0, "ModelView");
        InputMode::registerQml();
    }

    void turnsWithoutRolling()
    {
        Orbit orbit;
        orbit.rotate(100, 0, 200);
        QCOMPARE(orbit.turn, -135.0);
        QCOMPARE(orbit.tilt, Orbit().tilt);
        // Never over the top, however far the drag.
        orbit.rotate(0, 5000, 200);
        QCOMPARE(orbit.tilt, 89.0);
        orbit.rotate(0, -9000, 200);
        QCOMPARE(orbit.tilt, -89.0);
        // Two half turns are back where it began.
        Orbit round;
        round.rotate(200, 0, 200);
        round.rotate(200, 0, 200);
        QVERIFY(qAbs(round.turn - Orbit().turn) < 1e-9);
    }

    void zoomsWithinReason()
    {
        Orbit orbit;
        orbit.zoomBy(2);
        QCOMPARE(orbit.distance, 0.5);
        for (int i = 0; i < 100; ++i)
            orbit.zoomBy(2);
        QVERIFY(orbit.distance > 0);
        orbit.zoomBy(0);
        QVERIFY(orbit.distance > 0);
    }

    void dragsAcrossTheView()
    {
        // Moving sideways is at right angles to the way it's looked at.
        Orbit orbit;
        orbit.drag(50, 30, 200);
        const auto from = orbit.towardsCamera();
        QVERIFY(qAbs(from[0] * orbit.pan[0] + from[1] * orbit.pan[1] + from[2] * orbit.pan[2]) < 1e-9);
        // z up becomes y up without mirroring the model.
        QCOMPARE(Orbit::toWorld({0, 0, 1}, true), (Orbit::Vector{0, 1, 0}));
        QCOMPARE(Orbit::toWorld({0, 1, 0}, true), (Orbit::Vector{0, 0, -1}));
    }

    void mouseTurnsAModel()
    {
        QTemporaryDir dir;
        QString path = qEnvironmentVariable("FOLIO_MODEL");
        if (path.isEmpty()) {
            path = dir.filePath("box.stl");
            QVERIFY(writeBox(path));
        }
        Preview preview(path);
        QVERIFY(preview.window());
        QCOMPARE(preview.previewer.viewer(), QString("model"));
        QTRY_VERIFY_WITH_TIMEOUT(preview.status() != Loading, 20000);
        if (!canDraw())
            QSKIP("F3D isn't here, or has nothing to draw with (no EGL)");
        QCOMPARE(preview.status(), int(Ready));
        QQuickItem *view = preview.view();
        QQuickWindow *window = preview.window();
        const QImage before = shot(window, "1-start");

        const QPoint middle = view->mapToScene(QPointF(view->width() / 2, view->height() / 2)).toPoint();
        const double turn = view->property("turn").toDouble(), tilt = view->property("tilt").toDouble();
        QTest::mousePress(window, Qt::LeftButton, {}, middle);
        QTest::mouseMove(window, middle + QPoint(60, 0));
        QTest::mouseMove(window, middle + QPoint(150, 40));
        QTest::mouseRelease(window, Qt::LeftButton, {}, middle + QPoint(150, 40));
        QVERIFY(view->property("turn").toDouble() < turn);
        QVERIFY(view->property("tilt").toDouble() > tilt);
        QTRY_VERIFY(shot(window, "2-turned") != before);

        // Zooming, then back to how it began.
        QMetaObject::invokeMethod(window, "call", Q_ARG(QVariant, "zoomBy"), Q_ARG(QVariant, 1.25));
        QCOMPARE(view->property("distance").toDouble(), 0.8);
        QMetaObject::invokeMethod(window, "call", Q_ARG(QVariant, "fit"), Q_ARG(QVariant, QVariant()));
        QCOMPARE(view->property("turn").toDouble(), turn);
        QCOMPARE(view->property("distance").toDouble(), 1.0);
        QTRY_VERIFY(shot(window, "3-reset") == before);
    }

    void withoutF3dTheThumbnailShows()
    {
#ifdef FOLIO_HAS_MODEL_RENDERER
        QSKIP("Built with F3D");
#endif
        if (QFile::exists(FOLIO_MODEL_RENDERER))
            QSKIP("A Folio with F3D is installed");
        QTemporaryDir dir;
        QVERIFY(writeBox(dir.filePath("box.stl")));
        Preview preview(dir.filePath("box.stl"));
        QVERIFY(preview.window());
        QTRY_VERIFY(preview.window()->property("modelFailed").toBool());
        QTRY_VERIFY(!preview.view());
    }

    void stepsBetweenModelsAndOtherFiles()
    {
        QTemporaryDir dir;
        QVERIFY(writeBox(dir.filePath("a.stl")));
        QFile bad(dir.filePath("b.stl"));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("not a model\n");
        bad.close();
        QVERIFY(writeBox(dir.filePath("c.stl")));
        Preview preview(dir.filePath("a.stl"));
        QVERIFY(preview.window());
        QTRY_COMPARE(preview.previewer.count(), 3);
        QTRY_VERIFY_WITH_TIMEOUT(preview.status() != Loading, 20000);
        if (!canDraw())
            QSKIP("F3D isn't here, or has nothing to draw with (no EGL)");
        QCOMPARE(preview.status(), int(Ready));
        // A broken file is left to the thumbnail view, and the next one
        // still shows.
        preview.previewer.next();
        QTRY_VERIFY(preview.window()->property("modelFailed").toBool());
        QTRY_VERIFY(!preview.view());
        shot(preview.window(), "4-broken");
        preview.previewer.next();
        QTRY_COMPARE(preview.status(), int(Ready));
    }
};

QTEST_MAIN(TestModelView)
#include "test_modelview.moc"
