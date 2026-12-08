#include "ipc/ExternalCommandServer.h"
#include "ipc/ExternalCommandClientProxy.h"
#include "ipc/ExternalCommandMessage.h"

#include "net/SocketMultiplexer.h"
#include "net/TCPListenSocket.h"
#include "net/IDataSocket.h"
#include "io/IStream.h"
#include "base/IEventQueue.h"
#include "base/TMethodEventJob.h"
#include "base/Event.h"
#include "base/Log.h"

#include <utility>

ExternalCommandServer::ExternalCommandServer(IEventQueue *events, SocketMultiplexer *socketMultiplexer, int port)
    : m_events(events), m_socketMultiplexer(socketMultiplexer), m_address("127.0.0.1", port)
{
    init();
}

void ExternalCommandServer::init()
{
    m_socket = new TCPListenSocket(m_events, m_socketMultiplexer, IArchNetwork::kINET);

    m_address.resolve();

    m_events->adoptHandler(
        m_events->forIListenSocket().connecting(), m_socket,
        new TMethodEventJob<ExternalCommandServer>(
            this, &ExternalCommandServer::handleClientConnecting));
}

void ExternalCommandServer::listen() {
    m_socket->bind(m_address);
}

void ExternalCommandServer::setCommandHandler(const std::string &command,
                                              std::function<void()> handler)
{
    m_commandHandlers[command] = std::move(handler);
}

void ExternalCommandServer::handleClientConnecting(const Event &, void *)
{
    barrier::IStream *stream = m_socket->accept();
    if (stream == NULL)
    {
        return;
    }

    LOG((CLOG_DEBUG "accepted ExternalCommand client connection"));

    ExternalCommandClientProxy *proxy = nullptr;
    bool rejected = false;
    size_t clientCount = 0;
    {
        std::lock_guard<std::mutex> lock(m_clientsMutex);
        clientCount = m_clients.size();
        if (clientCount >= kMaxClients) {
            rejected = true;
        }
        else {
            proxy = new ExternalCommandClientProxy(*stream, m_events);
            m_clients.push_back(proxy);
        }
    }

    if (rejected) {
        LOG((CLOG_WARN "too many external command clients (%d), rejecting connection",
             (int)clientCount));
        // closing the stream also removes it from the multiplexer
        delete stream;
        return;
    }

    m_events->adoptHandler(
        m_events->forExternalCommandClientProxy().disconnected(), proxy,
        new TMethodEventJob<ExternalCommandServer>(
            this, &ExternalCommandServer::handleClientDisconnected));

    m_events->adoptHandler(
        m_events->forExternalCommandClientProxy().messageReceived(), proxy,
        new TMethodEventJob<ExternalCommandServer>(
            this, &ExternalCommandServer::handleMessageReceived));

    m_events->addEvent(Event(
        m_events->forExternalCommandServer().clientConnected(), this, proxy, Event::kDontFreeData));
}

void ExternalCommandServer::handleClientDisconnected(const Event &e, void *)
{
    auto *proxy = static_cast<ExternalCommandClientProxy *>(e.getTarget());

    std::lock_guard<std::mutex> lock(m_clientsMutex);
    m_clients.remove(proxy);
    deleteClient(proxy);

    LOG((CLOG_DEBUG "external command client proxy removed, connected=%d", m_clients.size()));
}

void ExternalCommandServer::handleMessageReceived(const Event &e, void *)
{
    auto *m = static_cast<ExternalCommandMessage *>(e.getDataObject());
    if (m == nullptr) {
        LOG((CLOG_WARN "external command message is null"));
        return;
    }

    // reserved commands are handled internally and never reach the input filter
    auto handler = m_commandHandlers.find(m->getData());
    if (handler != m_commandHandlers.end()) {
        LOG((CLOG_DEBUG "External command %s (reserved)", m->getData().c_str()));
        handler->second();
        // the event that carried this message was marked kDontFreeData
        delete m;
        return;
    }

    LOG((CLOG_DEBUG "External command %s", m->getData().c_str()));
    Event event(m_events->forExternalCommandServer().messageReceived(), this);
    event.setDataObject(e.getDataObject());
    m_events->addEvent(event);
}

ExternalCommandServer::~ExternalCommandServer()
{
    // remove the handler while the socket is still alive; it's the map key.
    m_events->removeHandler(m_events->forIListenSocket().connecting(), m_socket);

    if (m_socket != nullptr)
    {
        delete m_socket;
        m_socket = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(m_clientsMutex);
        ClientList::iterator it;
        for (it = m_clients.begin(); it != m_clients.end(); it++)
        {
            deleteClient(*it);
        }
        m_clients.clear();
    }
}

void ExternalCommandServer::deleteClient(ExternalCommandClientProxy *proxy)
{
    m_events->removeHandler(m_events->forExternalCommandClientProxy().messageReceived(), proxy);
    m_events->removeHandler(m_events->forExternalCommandClientProxy().disconnected(), proxy);
    delete proxy;
}