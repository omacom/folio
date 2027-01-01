#pragma once

#include <QHash>
#include <QObject>

// Vim's movement keys, for those who turn them on with vimKeys=true in
// ~/.config/folio/folio.conf: h, j, k and l are the arrows (with Shift,
// Shift+arrows, extending the selection), gg is Home and G is End. Keys
// going into a text field (the path bar, a search, a rename) stay letters,
// and so does every other letter: it still narrows the folder. A key that
// is a shortcut of its own keeps it: K plays and pauses a video or a song
// in the preview. Space, which marks items one by one, is the folder
// pane's own (see Selecting.mark).
class VimKeys : public QObject {
    Q_OBJECT

public:
    explicit VimKeys(QObject *parent = nullptr);

    // Installs the keys on the application when the setting is on.
    static void install(QObject *app);
    static bool installed();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    // The first g of gg, waiting for the second.
    bool m_g = false;
    // What each letter held down was pressed as, to repeat and let go of
    // the same: an arrow, Home or End, or nothing for a g that waits.
    struct Down {
        int to;
        Qt::KeyboardModifiers modifiers;
    };
    QHash<int, Down> m_down;
};
