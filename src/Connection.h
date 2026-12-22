#ifndef UAMQP_PHP_CONNECTION_H
#define UAMQP_PHP_CONNECTION_H
#include "azure_c_shared_utility/platform.h"
#include "azure_c_shared_utility/tlsio.h"
#include "azure_c_shared_utility/socketio.h"
#include "azure_uamqp_c/uamqp.h"
#include <phpcpp.h>
#include <vector>
#include "Session.h"

class Session;
class Consumer;
class Message;
struct PublishResult;

class Connection : public Php::Base
{
private:
    std::string host;
    int port;
    bool useTls;
    std::string keyName;
    std::string key;
    bool debug;
    bool isConnected = false;
    bool closeRequested = false;
    bool platformInitialized = false;
    bool doingWork = false;
    bool receiverRunActive = false;
    bool closing = false;
    bool ioError = false;
    bool connectionFailed = false;
    std::string connectionId;

    Session *session = NULL;
    Consumer *consumer = NULL;

    CONNECTION_HANDLE connection = NULL;
    XIO_HANDLE sasl_io = NULL;
    XIO_HANDLE socket_io = NULL;
    SASL_PLAIN_CONFIG sasl_plain_config{};
    TLSIO_CONFIG tls_io_config{};
    SOCKETIO_CONFIG socketio_config{};
    const IO_INTERFACE_DESCRIPTION* tlsio_interface = NULL;
    SASLCLIENTIO_CONFIG sasl_io_config{};
    SASL_MECHANISM_HANDLE sasl_mechanism_handle = NULL;
    XIO_HANDLE tls_io = NULL;

    static void onConnectionState(void *context, CONNECTION_STATE state, CONNECTION_STATE previous) noexcept;
    void ensureCanPublish() const;
    PublishResult publishMessage(const std::string &resourceName, Message &message, int64_t timeoutMs);
    std::vector<PublishResult> publishBulk(const std::string &resourceName, const std::vector<Message *> &messages,
                                          int64_t timeoutMs);

public:
    Connection();
    virtual ~Connection();

    void __construct(Php::Parameters &params);
    void publish(Php::Parameters &params);
    Php::Value publishWithResult(Php::Parameters &params);
    Php::Value publishBulkWithResult(Php::Parameters &params);
    void setCallback(Php::Parameters &params);
    void consume();
    Php::Value wasCloseRequested();
    void close();

    void connect();
    std::string getHost();
    Session* getSession();
    CONNECTION_HANDLE getConnectionHandler();
    void doWork();
    bool isDebugOn();
    bool isDoingWork() const;
    bool hasIoError() const;
    bool hasConnectionFailed() const;
    void handleIoError();
    void trace(const std::string &event, const std::string &fields = "") const;
    static std::string quote(const std::string &value);
};

#endif
