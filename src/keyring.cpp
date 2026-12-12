#include "keyring.h"

#include <QLibrary>
#include <QPointer>
#include <memory>
#include <type_traits>

// GIO's headers use `signals` as a struct member, which Qt defines as a
// keyword.
#undef signals
#include <gio/gio.h>
#define signals Q_SIGNALS

namespace {

// libsecret's calls Folio makes, resolved once; all of them or none.
struct Secrets {
    using Clear = void (*)(const void *schema, GHashTable *attributes, GCancellable *, GAsyncReadyCallback, gpointer);
    using ClearFinish = gboolean (*)(GAsyncResult *, GError **);
    using Search = void (*)(const void *schema, GHashTable *attributes, int flags, GCancellable *, GAsyncReadyCallback,
                            gpointer);
    using SearchFinish = GList *(*)(GAsyncResult *, GError **);
    using Attributes = GHashTable *(*)(gpointer retrievable);
    using Retrieve = void (*)(gpointer retrievable, GCancellable *, GAsyncReadyCallback, gpointer);
    using RetrieveFinish = gpointer (*)(gpointer retrievable, GAsyncResult *, GError **);
    using Text = const gchar *(*)(gpointer value);
    using Unref = void (*)(gpointer value);
    using Store = void (*)(const void *schema, GHashTable *attributes, const gchar *collection, const gchar *label,
                           const gchar *password, GCancellable *, GAsyncReadyCallback, gpointer);
    using StoreFinish = gboolean (*)(GAsyncResult *, GError **);

    const void *const *networkSchema = nullptr;
    Clear clear = nullptr;
    ClearFinish clearFinish = nullptr;
    Search search = nullptr;
    SearchFinish searchFinish = nullptr;
    Attributes attributes = nullptr;
    Retrieve retrieve = nullptr;
    RetrieveFinish retrieveFinish = nullptr;
    Text text = nullptr;
    Unref unrefValue = nullptr;
    Store store = nullptr;
    StoreFinish storeFinish = nullptr;

    bool loaded() const { return clear; }

    static const Secrets &get() {
        static const Secrets secrets = [] {
            Secrets found;
            QLibrary library(QStringLiteral("secret-1"), 0);
            if (!library.load())
                return found;
            const auto resolve = [&library](auto &into, const char *name) {
                into = reinterpret_cast<std::remove_reference_t<decltype(into)>>(library.resolve(name));
                return into != nullptr;
            };
            // Kept loaded for the rest of the run, as its calls finish later.
            if (!resolve(found.networkSchema, "SECRET_SCHEMA_COMPAT_NETWORK") || !*found.networkSchema
                || !resolve(found.clear, "secret_password_clearv")
                || !resolve(found.clearFinish, "secret_password_clear_finish")
                || !resolve(found.search, "secret_password_searchv")
                || !resolve(found.searchFinish, "secret_password_search_finish")
                || !resolve(found.attributes, "secret_retrievable_get_attributes")
                || !resolve(found.retrieve, "secret_retrievable_retrieve_secret")
                || !resolve(found.retrieveFinish, "secret_retrievable_retrieve_secret_finish")
                || !resolve(found.text, "secret_value_get_text") || !resolve(found.unrefValue, "secret_value_unref")
                || !resolve(found.store, "secret_password_storev")
                || !resolve(found.storeFinish, "secret_password_store_finish"))
                found = {};
            return found;
        }();
        return secrets;
    }
};

// libsecret's SECRET_SEARCH_UNLOCK: a locked keyring is asked to open, as
// GVfs's own lookups do.
constexpr int searchUnlock = 1 << 1;

// The account's attributes as GVfs sets them: none left empty, as GVfs
// leaves out the ones it hasn't (a domain, often), and one kept with fewer
// is still found by more.
GHashTable *attributesOf(const QString &server, const QString &protocol, const QString &user = {},
                         const QString &domain = {}) {
    GHashTable *attributes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    const auto add = [attributes](const char *name, const QString &value) {
        if (!value.isEmpty())
            g_hash_table_insert(attributes, g_strdup(name), g_strdup(value.toUtf8().constData()));
    };
    add("server", server);
    add("protocol", protocol);
    add("user", user);
    add("domain", domain);
    return attributes;
}

// What a call carries to its answer: the attributes it was given, released
// then, and who's waiting.
struct Pending {
    GHashTable *attributes;
    QPointer<QObject> context;
    std::function<void(const QString &)> then;
    ~Pending() { g_hash_table_unref(attributes); }
};

struct Finding {
    Keyring::Account account;
    QPointer<QObject> context;
    std::function<void(const Keyring::Account &, const QString &)> then;
    GHashTable *attributes = nullptr;
    GObject *item = nullptr;
    ~Finding() {
        if (attributes)
            g_hash_table_unref(attributes);
        if (item)
            g_object_unref(item);
    }
    void answer(const QString &password) {
        if (context && then)
            then(password.isEmpty() ? Keyring::Account{} : account, password);
    }
};

void read(GObject *, GAsyncResult *result, gpointer data) {
    std::unique_ptr<Finding> finding(static_cast<Finding *>(data));
    const Secrets &secrets = Secrets::get();
    GError *error = nullptr;
    gpointer value = secrets.retrieveFinish(finding->item, result, &error);
    if (error)
        g_error_free(error);
    QString password;
    if (value) {
        const gchar *text = secrets.text(value);
        password = text ? QString::fromUtf8(text) : QString();
        secrets.unrefValue(value);
    }
    finding->answer(password);
}

void found(GObject *, GAsyncResult *result, gpointer data) {
    std::unique_ptr<Finding> finding(static_cast<Finding *>(data));
    const Secrets &secrets = Secrets::get();
    GError *error = nullptr;
    GList *items = secrets.searchFinish(result, &error);
    // A keyring that wouldn't answer is the same as one with nothing kept:
    // the password is asked for.
    if (error)
        g_error_free(error);
    if (!items || !finding->context) {
        g_list_free_full(items, g_object_unref);
        finding->answer({});
        return;
    }
    // The first, as GVfs takes: with the user and domain it was kept for,
    // which the address may not have named.
    finding->item = G_OBJECT(g_object_ref(items->data));
    g_list_free_full(items, g_object_unref);
    GHashTable *attributes = secrets.attributes(finding->item);
    const auto value = [attributes](const char *name) {
        const auto *text = static_cast<const char *>(g_hash_table_lookup(attributes, name));
        return text ? QString::fromUtf8(text) : QString();
    };
    finding->account.user = value("user");
    finding->account.domain = value("domain");
    g_hash_table_unref(attributes);
    if (finding->account.user.isEmpty()) {
        finding->answer({});
        return;
    }
    Finding *reading = finding.release();
    secrets.retrieve(reading->item, nullptr, read, reading);
}

void stored(GObject *, GAsyncResult *result, gpointer data) {
    std::unique_ptr<Pending> pending(static_cast<Pending *>(data));
    GError *error = nullptr;
    // Not kept is asked for next time, as it was before.
    Secrets::get().storeFinish(result, &error);
    if (error)
        g_error_free(error);
}

void cleared(GObject *, GAsyncResult *result, gpointer data) {
    std::unique_ptr<Pending> pending(static_cast<Pending *>(data));
    GError *error = nullptr;
    // Nothing kept is no error.
    Secrets::get().clearFinish(result, &error);
    QString why;
    if (error) {
        why = QString::fromUtf8(error->message);
        g_error_free(error);
    }
    if (pending->context && pending->then)
        pending->then(why);
}

} // namespace

namespace Keyring {

void lookup(const Account &account, QObject *context,
            std::function<void(const Account &, const QString &)> then) {
    const Secrets &secrets = Secrets::get();
    if (!secrets.loaded() || account.server.isEmpty()) {
        if (then)
            then({}, {});
        return;
    }
    auto *finding = new Finding{account, QPointer<QObject>(context), std::move(then)};
    finding->attributes = attributesOf(account.server, account.protocol, account.user, account.domain);
    secrets.search(*secrets.networkSchema, finding->attributes, searchUnlock, nullptr, found, finding);
}

void keepForSession(const Account &account, const QString &password) {
    const Secrets &secrets = Secrets::get();
    if (!secrets.loaded() || account.server.isEmpty() || account.user.isEmpty() || password.isEmpty())
        return;
    auto *pending = new Pending{attributesOf(account.server, account.protocol, account.user, account.domain), {}, {}};
    const QByteArray label = QStringLiteral("%1://%2@%3/").arg(account.protocol, account.user, account.server).toUtf8();
    // libsecret's own name for the collection that lasts the session.
    secrets.store(*secrets.networkSchema, pending->attributes, "session", label.constData(),
                  password.toUtf8().constData(), nullptr, stored, pending);
}

void forget(const QString &server, const QString &protocol, QObject *context,
            std::function<void(const QString &)> then) {
    const Secrets &secrets = Secrets::get();
    if (!secrets.loaded() || server.isEmpty()) {
        if (then)
            then({});
        return;
    }
    auto *pending = new Pending{attributesOf(server, protocol), QPointer<QObject>(context), std::move(then)};
    secrets.clear(*secrets.networkSchema, pending->attributes, nullptr, cleared, pending);
}

} // namespace Keyring
