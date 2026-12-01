#pragma once

#include <QHostAddress>
#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStringList>
#include <QTcpServer>
#include <QUrl>
#include <memory>
#include <optional>

// The HTTP proxy mpv's http and https requests go through, so that no video
// URL from someone else's event can have them reach this machine or the
// local network, whatever it leads to: a redirect, a playlist entry, or an
// HLS variant or segment. Other TCP connections mpv makes (a tcp:// or
// httpproxy:// URL in a manifest) skip it and are confined only to its
// port, at any address, by confineTcpTo. It listens on 127.0.0.1 alone, at a port the
// system picks, and takes two kinds of request, each on its own connection:
//
// - a plain http GET or HEAD in absolute form (GET http://host/path), sent
//   on to the host in origin form with "Connection: close", so the next
//   request, which may be for another host, comes on a new connection and is
//   checked again; and
// - CONNECT host:443, for https, answered by a tunnel through which the TLS
//   is mpv's own. A redirect to a new host, or a segment on another one, is
//   a new CONNECT, and so a new check.
//
// The host is checked as Fetcher's publicHostsOnly checks it: refused by its
// name or literal address (Fetcher::isLocalHost, isHomeNetworkName), then
// looked up, every address it resolves to having to be public. The
// connection then goes to one of those checked addresses, never to the name,
// so a second answer to the same name (DNS rebinding) cannot move it. Only
// the web's own ports are taken (80 for http, 443 for CONNECT), so a URL
// cannot reach a service that is not a web server; everything else is
// refused with 403, and a request that is not HTTP with 400.
//
// It holds few connections, a small request head that must arrive quickly,
// and little data in memory: it reads from one side only as fast as the
// other takes it.
class VideoProxy : public QObject {
    Q_OBJECT

public:
    struct Limits {
        int maxConnections = 32;
        // The request line and headers, which mpv keeps to a few hundred
        // bytes.
        qint64 maxHeadBytes = 16 * 1024;
        // How long a new connection has to send its request.
        int headTimeoutMs = 10 * 1000;
        // The lookup and the connection to the host, together.
        int connectTimeoutMs = 30 * 1000;
        // How long an open relay may go without a byte either way. Long,
        // since a paused video's stream rests until mpv's cache wants more.
        int idleTimeoutMs = 10 * 60 * 1000;
        // The most each direction holds in memory.
        qint64 bufferBytes = 256 * 1024;
        // The ports taken for plain http and for CONNECT; only tests, whose
        // servers have their own ports, change them.
        quint16 httpPort = 80;
        quint16 tunnelPort = 443;
    };

    explicit VideoProxy(QObject *parent = nullptr);
    ~VideoProxy() override;

    void setLimits(const Limits &limits) { m_limits = limits; }
    Limits limits() const { return m_limits; }

    // Listens on 127.0.0.1 at a port the system picks.
    bool listen();
    QHostAddress address() const { return m_server.serverAddress(); }
    quint16 port() const { return m_server.serverPort(); }
    QString errorString() const { return m_server.errorString(); }
    // The connections open now.
    int connections() const { return *m_connections; }

private:
    class Connection;
    void accept();

    QTcpServer m_server;
    Limits m_limits;
    // Shared with each connection, which counts itself out when it goes,
    // even after the proxy.
    std::shared_ptr<int> m_connections = std::make_shared<int>(0);
};

// How `readstr play` runs mpv behind the proxy.
namespace VideoPlayer {
// What FFmpeg may open, for mpv's own streams and for what a demuxer (HLS)
// opens in turn: http and https, the tls and tcp under them, httpproxy,
// which https goes through the proxy with, crypto for encrypted HLS, and
// data: URIs. Everything else (rtmp, rtsp's udp, ftp, file, udp, unix...)
// is left out, since it would not go through the proxy.
inline constexpr char protocolWhitelist[] = "http,https,tls,tcp,httpproxy,crypto,data";
// What FFmpeg may demux, the forms a web video (NIP-71's mp4, webm and HLS
// among them) comes in, with HLS's and DASH's segments, audio renditions
// and subtitles, which FFmpeg holds to the same list. It leaves out rtsp,
// whose demuxer opens tcp:// itself, past the proxy, and sdp and rtp,
// which open udp.
inline constexpr char formatWhitelist[] =
    "mov,mp4,matroska,webm,hls,dash,mpegts,mp3,aac,ac3,eac3,ogg,flac,wav,webvtt";
// mpv's options for playing `url` through the proxy at 127.0.0.1:`port`,
// with "--" before the URL so no URL can pass for an option.
QStringList mpvArguments(quint16 port, const QUrl &url);
// mpv's environment: `base` with no_proxy gone, which FFmpeg would follow
// to skip the proxy, and the proxy as http_proxy and https_proxy for any
// helper mpv runs.
QProcessEnvironment mpvEnvironment(quint16 port, QProcessEnvironment base);
// The Landlock ABI this kernel offers, or 0 without Landlock or when this
// build's headers predate its network rules. From 4 it can confine a
// process's TCP connections to given ports.
int landlockAbi();
// Whether mpv can be confined (landlockAbi() >= 4). Without it the
// protocols the whitelist keeps for the proxy's sake, tcp, tls and
// httpproxy, could still name a host on the local network directly, in a
// playlist or manifest, so mpv is not run at all.
bool canConfine();
#ifdef READSTR_TESTS
// Has canConfine() answer `available`, or the kernel again with nullopt,
// so tests do not depend on the kernel they run on.
void setConfinementForTests(std::optional<bool> available);
#endif
// Has `process`, and whatever it runs, connect over TCP to `port` alone, at
// any address, from before it starts, so a protocol that does not go
// through the proxy (an httpproxy:// or tcp:// URL a manifest names, say)
// cannot reach a host on the local network. Any address, since Landlock
// rules name ports only: a listener on that port elsewhere stays
// reachable. When the confinement fails in the child, so does the start,
// rather than run mpv unconfined. Returns false, setting nothing, when this
// build cannot confine at all.
bool confineTcpTo(QProcess &process, quint16 port);
}
