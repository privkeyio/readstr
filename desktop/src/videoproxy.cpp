#include "videoproxy.h"

#include <QHostInfo>
#include <QPointer>
#include <QTcpSocket>
#include <QTimer>

#include "fetcher.h"

#include <cctype>
#include <cerrno>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#if __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#endif

// Built against headers that know Landlock's network rules (Linux 6.7), or
// mpv cannot be confined however new the kernel, and landlockAbi() says so
// rather than report an ABI this build cannot use.
#if defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_add_rule) && defined(SYS_landlock_restrict_self) \
    && defined(LANDLOCK_CREATE_RULESET_VERSION) && defined(LANDLOCK_ACCESS_NET_CONNECT_TCP)
#define READSTR_LANDLOCK_NET 1
#endif

namespace {
QByteArray reasonPhrase(int status) {
    switch (status) {
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 408: return "Request Timeout";
    case 431: return "Request Header Fields Too Large";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "Error";
    }
}

QByteArray response(int status, const QByteArray &why) {
    const QByteArray body = why + '\n';
    return "HTTP/1.1 " + QByteArray::number(status) + ' ' + reasonPhrase(status)
        + "\r\nContent-Type: text/plain\r\nContent-Length: " + QByteArray::number(body.size())
        + "\r\nConnection: close\r\n\r\n" + body;
}

// A token's characters (RFC 9110), which a method and a header's name are
// made of.
bool isToken(const QByteArray &text) {
    if (text.isEmpty())
        return false;
    static const QByteArray marks = "!#$%&'*+-.^_`|~";
    for (const char c : text)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || marks.contains(c)))
            return false;
    return true;
}

// Whether `text` holds a control character other than a tab, which no
// request line or header value may carry.
bool hasControl(const QByteArray &text) {
    for (const char c : text)
        if ((static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7f)
            return true;
    return false;
}

// The port `authority` (host:port, or [IPv6]:port) names: 0 when it names
// none, and -1 when what follows its colon is not a port. A port is the
// digits of a number from 1 to 65535 alone, without a sign, white space or a
// leading zero, so no two spellings name the same port.
int authorityPort(const QByteArray &authority) {
    const qsizetype bracket = authority.startsWith('[') ? authority.indexOf(']') : 0;
    if (bracket < 0)
        return -1;
    const qsizetype colon = authority.indexOf(':', bracket);
    if (colon < 0)
        return bracket > 0 && bracket != authority.size() - 1 ? -1 : 0;
    const QByteArray digits = authority.mid(colon + 1);
    if (digits.isEmpty() || digits.size() > 5 || digits.front() == '0')
        return -1;
    for (const char c : digits)
        if (c < '0' || c > '9')
            return -1;
    const int port = digits.toInt();
    return port <= 65535 ? port : -1;
}

// Headers about this hop alone, which are not sent on: the client's to the
// proxy, and the ones the proxy sets itself.
bool isHopHeader(const QByteArray &name) {
    static const QList<QByteArray> hop = {"host", "connection", "proxy-connection", "keep-alive",
                                          "proxy-authorization", "te", "trailer", "upgrade"};
    return hop.contains(name.toLower());
}
}

// One client connection: its request head is read and checked, the host is
// looked up and checked, and the connection to one of its checked addresses
// is relayed, until either side closes.
class VideoProxy::Connection : public QObject {
public:
    Connection(QTcpSocket *client, const Limits &limits, std::shared_ptr<int> count, QObject *parent)
        : QObject(parent), m_client(client), m_limits(limits), m_count(std::move(count)) {
        ++*m_count;
        m_client->setParent(this);
        m_client->setReadBufferSize(m_limits.bufferBytes);
        m_timer.setSingleShot(true);
        connect(&m_timer, &QTimer::timeout, this, &Connection::timedOut);
        connect(m_client, &QTcpSocket::readyRead, this, &Connection::clientReadable);
        connect(m_client, &QTcpSocket::bytesWritten, this, [this] {
            if (m_state == State::Relaying) {
                moved();
                pump(m_upstream, m_client);
            }
        });
        connect(m_client, &QTcpSocket::disconnected, this, &Connection::finish);
        connect(m_client, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError error) {
            if (error != QAbstractSocket::RemoteHostClosedError)
                finish();
        });
        m_timer.start(m_limits.headTimeoutMs);
        clientReadable();
    }

    ~Connection() override {
        if (m_lookup >= 0)
            QHostInfo::abortHostLookup(m_lookup);
        --*m_count;
    }

private:
    enum class State { Head, LookingUp, Connecting, Relaying, Done };

    void clientReadable() {
        switch (m_state) {
        case State::Head:
            readHead();
            break;
        case State::Relaying:
            if (m_tunnel)
                pump(m_client, m_upstream);
            else
                // A plain request is sent on whole, and nothing that follows
                // it on this connection goes to the same host: it may be
                // meant for another one.
                m_client->readAll();
            break;
        default:
            // Held in the read buffer, which stops filling at its limit,
            // until the tunnel is open.
            break;
        }
    }

    void readHead() {
        m_head += m_client->read(m_limits.maxHeadBytes - m_head.size());
        const qsizetype end = m_head.indexOf("\r\n\r\n");
        if (end < 0) {
            if (m_head.size() >= m_limits.maxHeadBytes)
                refuse(431, "the request's head is too large");
            return;
        }
        // What came after the head, which only a tunnel sends on.
        m_early = m_head.mid(end + 4);
        m_head.truncate(end);
        parse();
    }

    void parse() {
        // The head was cut before its final CRLF, so its last line has none.
        const QList<QByteArray> lines = m_head.split('\n');
        QList<QByteArray> clean;
        for (qsizetype i = 0; i < lines.size(); ++i) {
            const QByteArray &line = lines.at(i);
            const bool last = i == lines.size() - 1;
            if (!last && !line.endsWith('\r'))
                return refuse(400, "a line of the request does not end with CRLF");
            // The last line keeps any CR, which the control check refuses.
            clean << (last ? line : line.chopped(1));
        }

        const QList<QByteArray> request = clean.constFirst().split(' ');
        if (request.size() != 3 || !isToken(request.at(0)) || request.at(1).isEmpty() || hasControl(request.at(1))
            || (request.at(2) != "HTTP/1.1" && request.at(2) != "HTTP/1.0"))
            return refuse(400, "the request line is not HTTP");
        QList<QPair<QByteArray, QByteArray>> headers;
        for (qsizetype i = 1; i < clean.size(); ++i) {
            const QByteArray &line = clean.at(i);
            const qsizetype colon = line.indexOf(':');
            // A line that starts with white space continues the one before
            // (obsolete folding), which RFC 9112 has a proxy refuse.
            if (colon <= 0 || !isToken(line.left(colon)) || hasControl(line))
                return refuse(400, "a header of the request is not HTTP");
            headers.append({line.left(colon), line.mid(colon + 1).trimmed()});
        }

        const QByteArray &method = request.at(0);
        const QByteArray &target = request.at(1);
        if (method == "CONNECT")
            return parseConnect(target);
        if (method != "GET" && method != "HEAD")
            return refuse(403, "only GET, HEAD and CONNECT are taken");
        parsePlain(method, target, request.at(2), headers);
    }

    void parseConnect(const QByteArray &target) {
        // host:port, with an IPv6 address in brackets, as an https URL's
        // authority is.
        const QUrl url = QUrl::fromEncoded("https://" + target + '/', QUrl::StrictMode);
        const int port = authorityPort(target);
        if (!url.isValid() || url.host().isEmpty() || port < 1 || url.port() != port || !url.userInfo().isEmpty()
            || url.path() != QLatin1String("/") || target.contains('/') || target.contains('@'))
            return refuse(400, "CONNECT needs a host and a port");
        // Any port, since what makes a host safe to reach is its address,
        // checked below, and video is served on ports other than 443 too.
        m_port = quint16(port);
        m_tunnel = true;
        check(url);
    }

    void parsePlain(const QByteArray &method, const QByteArray &target, const QByteArray &version,
                    const QList<QPair<QByteArray, QByteArray>> &headers) {
        if (!target.toLower().startsWith("http://"))
            return refuse(403, "only http URLs in absolute form are taken; https goes through CONNECT");
        const QUrl url = QUrl::fromEncoded(target, QUrl::StrictMode);
        if (!url.isValid() || url.host().isEmpty() || !url.userInfo().isEmpty() || url.hasFragment())
            return refuse(400, "the request's URL is not valid");
        for (const auto &[name, value] : headers) {
            const QByteArray lower = name.toLower();
            // The body would go nowhere: nothing but the head is sent on.
            if (lower == "transfer-encoding" || (lower == "content-length" && value != "0"))
                return refuse(400, "a GET or HEAD with a body is not taken");
        }

        // The path and query as given, in origin form.
        const qsizetype authorityEnd = [&target] {
            for (qsizetype i = 7; i < target.size(); ++i)
                if (target.at(i) == '/' || target.at(i) == '?')
                    return i;
            return target.size();
        }();
        // Any port, as for CONNECT, but spelled as one.
        const int port = authorityPort(target.mid(7, authorityEnd - 7));
        if (port < 0 || url.port(80) != (port == 0 ? 80 : port))
            return refuse(400, "the request's URL is not valid");
        m_port = port == 0 ? 80 : quint16(port);
        QByteArray path = target.mid(authorityEnd);
        if (!path.startsWith('/'))
            path.prepend('/');
        QByteArray host = url.host(QUrl::FullyEncoded).toLatin1();
        if (host.contains(':'))
            host = '[' + host + ']';
        if (m_port != 80)
            host += ':' + QByteArray::number(m_port);

        // A Connection header names more headers that are for this hop alone
        // (RFC 9110 7.6.1), which go no further than the hop headers do.
        QList<QByteArray> named;
        for (const auto &[name, value] : headers)
            if (name.compare("connection", Qt::CaseInsensitive) == 0
                || name.compare("proxy-connection", Qt::CaseInsensitive) == 0)
                for (const QByteArray &token : value.split(','))
                    named << token.trimmed().toLower();
        m_send = method + ' ' + path + ' ' + version + "\r\nHost: " + host + "\r\n";
        for (const auto &[name, value] : headers)
            if (!isHopHeader(name) && !named.contains(name.toLower()))
                m_send += name + ": " + value + "\r\n";
        m_send += "Connection: close\r\n\r\n";
        m_early.clear();
        check(url);
    }

    void check(const QUrl &url) {
        const QString host = url.host();
        if (Fetcher::isLocalHost(host) || Fetcher::isHomeNetworkName(host))
            return refuse(403, "refused a host on this machine or the local network");
        m_timer.start(m_limits.connectTimeoutMs);
        // A literal address was judged above, and is its own pin.
        const QHostAddress literal(host);
        if (!literal.isNull()) {
            m_candidates = {literal};
            return connectNext();
        }
        m_state = State::LookingUp;
        m_lookup = Fetcher::lookUpHost(url.host(QUrl::FullyEncoded), this,
                                       [this](const QList<QHostAddress> &addresses, const QString &error) {
                                           lookedUp(addresses, error);
                                       });
    }

    void lookedUp(const QList<QHostAddress> &addresses, const QString &error) {
        m_lookup = -1;
        if (m_state != State::LookingUp)
            return;
        if (!error.isEmpty() || addresses.isEmpty())
            return refuse(502, "could not look the host up");
        if (!Fetcher::allPublic(addresses))
            return refuse(403, "refused a name that resolves to this machine or the local network");
        m_candidates = Fetcher::connectionCandidates(addresses);
        connectNext();
    }

    // Tries the checked addresses in turn, moving on only when one cannot
    // be connected to at all.
    void connectNext() {
        if (m_upstream) {
            m_upstream->disconnect(this);
            m_upstream->deleteLater();
            m_upstream = nullptr;
        }
        if (m_candidates.isEmpty())
            return refuse(502, "could not connect to the host");
        m_state = State::Connecting;
        m_upstream = new QTcpSocket(this);
        m_upstream->setReadBufferSize(m_limits.bufferBytes);
        connect(m_upstream, &QTcpSocket::connected, this, &Connection::upstreamConnected);
        connect(m_upstream, &QTcpSocket::readyRead, this, [this] {
            if (m_state == State::Relaying)
                pump(m_upstream, m_client);
        });
        connect(m_upstream, &QTcpSocket::bytesWritten, this, [this] {
            if (m_state != State::Relaying)
                return;
            moved();
            if (m_tunnel)
                pump(m_client, m_upstream);
        });
        connect(m_upstream, &QTcpSocket::disconnected, this, &Connection::upstreamClosed);
        connect(m_upstream, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError error) {
            if (m_state == State::Connecting)
                connectNext();
            else if (m_state == State::Relaying && error != QAbstractSocket::RemoteHostClosedError)
                finish();
        });
        m_upstream->connectToHost(m_candidates.takeFirst(), m_port);
    }

    void upstreamConnected() {
        m_state = State::Relaying;
        m_timer.start(m_limits.idleTimeoutMs);
        if (m_tunnel) {
            m_client->write("HTTP/1.1 200 Connection established\r\n\r\n");
            m_upstream->write(m_early);
            m_early.clear();
            pump(m_client, m_upstream);
        } else {
            m_upstream->write(m_send);
            m_client->readAll();
        }
    }

    // Moves what `from` has read to `to`, as much as `to` has room for, so
    // neither direction holds more than the limit in memory; the read
    // buffer's own limit then stops `from` reading from its peer.
    void pump(QTcpSocket *from, QTcpSocket *to) {
        while (from->bytesAvailable() > 0 && to->bytesToWrite() < m_limits.bufferBytes) {
            const QByteArray chunk = from->read(m_limits.bufferBytes - to->bytesToWrite());
            if (chunk.isEmpty())
                break;
            to->write(chunk);
            moved();
        }
        if (m_upstreamClosed && from == m_upstream && from->bytesAvailable() == 0)
            m_client->disconnectFromHost();
    }

    // A byte moved, read from one side or written to the other, so the idle
    // interval starts again: a client still taking what is queued for it,
    // however slowly, is not idle, while one that takes nothing still
    // expires once the whole interval passes.
    void moved() { m_timer.start(m_limits.idleTimeoutMs); }

    void upstreamClosed() {
        if (m_state != State::Relaying)
            return;
        // What it sent before closing still goes to the client, which is
        // then closed too.
        m_upstreamClosed = true;
        pump(m_upstream, m_client);
    }

    void timedOut() {
        switch (m_state) {
        case State::Head:
            return refuse(408, "the request did not arrive in time");
        case State::LookingUp:
        case State::Connecting:
            return refuse(504, "could not reach the host in time");
        default:
            return finish();
        }
    }

    void refuse(int status, const QByteArray &why) {
        if (m_state == State::Done)
            return;
        if (m_upstream)
            m_upstream->abort();
        m_state = State::Done;
        m_client->write(response(status, why));
        m_client->disconnectFromHost();
        // A client that never reads the answer is not waited for long.
        m_timer.start(m_limits.headTimeoutMs);
    }

    void finish() {
        // Aborting a socket can report its disconnection, and so come back.
        if (m_finished)
            return;
        m_finished = true;
        m_state = State::Done;
        m_timer.stop();
        if (m_upstream)
            m_upstream->abort();
        m_client->abort();
        deleteLater();
    }

    QTcpSocket *m_client;
    QTcpSocket *m_upstream = nullptr;
    const Limits m_limits;
    std::shared_ptr<int> m_count;
    QTimer m_timer;
    State m_state = State::Head;
    QByteArray m_head;
    QByteArray m_early;
    QByteArray m_send;
    bool m_tunnel = false;
    bool m_upstreamClosed = false;
    bool m_finished = false;
    quint16 m_port = 0;
    QList<QHostAddress> m_candidates;
    int m_lookup = -1;
};

VideoProxy::VideoProxy(QObject *parent) : QObject(parent) {
    connect(&m_server, &QTcpServer::pendingConnectionAvailable, this, &VideoProxy::accept);
}

VideoProxy::~VideoProxy() = default;

bool VideoProxy::listen() { return m_server.listen(QHostAddress::LocalHost, 0); }

void VideoProxy::accept() {
    while (QTcpSocket *client = m_server.nextPendingConnection()) {
        if (*m_connections >= m_limits.maxConnections) {
            client->write(response(503, "too many connections"));
            client->disconnectFromHost();
            connect(client, &QTcpSocket::disconnected, client, &QObject::deleteLater);
            QTimer::singleShot(m_limits.headTimeoutMs, client, [client] {
                client->abort();
                client->deleteLater();
            });
            continue;
        }
        new Connection(client, m_limits, m_connections, this);
    }
}

namespace VideoPlayer {
QStringList mpvArguments(quint16 port, const QUrl &url) {
    const QString whitelist = QString::fromLatin1(protocolWhitelist);
    // The command line outranks mpv.conf, but not the auto profiles
    // ([protocol.*], [extension.*] and conditional ones), which mpv applies
    // per file over it, nor a script; Landlock still limits TCP whatever
    // they change, though not UDP or local sockets.
    // The whitelists are appended, so the user's other FFmpeg options stay,
    // and win over whitelists the user's configuration sets.
    return {QStringLiteral("--http-proxy=http://127.0.0.1:%1").arg(port),
            // yt-dlp would fetch the page itself, around the proxy.
            QStringLiteral("--ytdl=no"),
            // mpv's own rule, stated so the user's configuration cannot
            // turn it off for a URL someone else chose.
            QStringLiteral("--load-unsafe-playlists=no"),
            QStringLiteral("--demuxer-lavf-o-append=protocol_whitelist=") + whitelist,
            QStringLiteral("--demuxer-lavf-o-append=format_whitelist=") + QString::fromLatin1(formatWhitelist),
            QStringLiteral("--stream-lavf-o-append=protocol_whitelist=") + whitelist,
            QStringLiteral("--"),
            url.toString(QUrl::FullyEncoded)};
}

QProcessEnvironment mpvEnvironment(quint16 port, QProcessEnvironment base) {
    base.remove(QStringLiteral("no_proxy"));
    base.remove(QStringLiteral("NO_PROXY"));
    const QString proxy = QStringLiteral("http://127.0.0.1:%1").arg(port);
    for (const char *name : {"http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY"})
        base.insert(QString::fromLatin1(name), proxy);
    return base;
}

#ifdef READSTR_TESTS
namespace {
std::optional<bool> &confinementForTests() {
    static std::optional<bool> available;
    return available;
}
}

void setConfinementForTests(std::optional<bool> available) { confinementForTests() = available; }
#endif

int landlockAbi() {
#ifdef READSTR_LANDLOCK_NET
    const long abi = syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    return abi > 0 ? int(abi) : 0;
#else
    return 0;
#endif
}

bool canConfine() {
#ifdef READSTR_TESTS
    if (confinementForTests())
        return *confinementForTests();
#endif
    return landlockAbi() >= 4;
}

bool confineTcpTo(QProcess &process, quint16 port) {
#ifdef READSTR_LANDLOCK_NET
    // Runs in the child between fork and exec, so it makes system calls
    // alone.
    QProcess *const child = &process;
    process.setChildProcessModifier([child, port] {
        landlock_ruleset_attr ruleset{};
        ruleset.handled_access_net = LANDLOCK_ACCESS_NET_CONNECT_TCP;
        const int fd = int(syscall(SYS_landlock_create_ruleset, &ruleset, sizeof ruleset, 0));
        if (fd < 0)
            child->failChildProcessModifier("could not confine mpv's connections with Landlock", errno);
        landlock_net_port_attr rule{};
        rule.allowed_access = LANDLOCK_ACCESS_NET_CONNECT_TCP;
        rule.port = port;
        // Landlock needs no_new_privs, which also keeps a setuid program
        // mpv might run from shedding the confinement.
        if (syscall(SYS_landlock_add_rule, fd, LANDLOCK_RULE_NET_PORT, &rule, 0) != 0
            || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || syscall(SYS_landlock_restrict_self, fd, 0) != 0) {
            const int error = errno;
            close(fd);
            child->failChildProcessModifier("could not confine mpv's connections with Landlock", error);
        }
        close(fd);
    });
    return true;
#else
    Q_UNUSED(process);
    Q_UNUSED(port);
    return false;
#endif
}
}
