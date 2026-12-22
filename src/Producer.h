#ifndef UAMQP_PHP_PRODUCER_H
#define UAMQP_PHP_PRODUCER_H
#include <chrono>
#include <string>
#include "azure_uamqp_c/uamqp.h"

class Session;

enum class PublishOutcome { Accepted, NotAccepted, Failed, Unknown };

struct PublishResult
{
    PublishOutcome outcome;
    const char *disposition;
    const char *errorCode;
    std::string errorCondition;
    std::string errorMessage;
};

class Producer
{
private:
    Session &session;
    const std::string resourceName;
    LINK_HANDLE link = nullptr;
    MESSAGE_SENDER_HANDLE sender = nullptr;
    ON_CONNECTION_CLOSED_EVENT_SUBSCRIPTION_HANDLE connectionCloseSubscription = nullptr;
    MESSAGE_SENDER_STATE senderState = MESSAGE_SENDER_STATE_IDLE;
    MESSAGE_SEND_RESULT sendResult = MESSAGE_SEND_ERROR;
    bool sendCompleted = false;
    bool hasPeerDisposition = false;
    bool rejected = false;
    bool linkDetached = false;
    bool connectionClosed = false;
    char sendErrorCondition[129] = {};
    char transportErrorCondition[129] = {};

    static void onSendComplete(void *context, MESSAGE_SEND_RESULT result, AMQP_VALUE deliveryState) noexcept;
    static void onSenderState(void *context, MESSAGE_SENDER_STATE state, MESSAGE_SENDER_STATE previous) noexcept;
    static void onLinkDetach(void *context, ERROR_HANDLE error) noexcept;
    static void onConnectionClose(void *context, ERROR_HANDLE error) noexcept;
    static void rememberCondition(char (&destination)[129], const char *condition) noexcept;
    const char *configureSender();
    PublishResult failure(bool submitted, const char *code, const char *message) const;

public:
    Producer(Session &session, const std::string &resourceName);
    ~Producer();
    Producer(const Producer &) = delete;
    Producer &operator=(const Producer &) = delete;

    bool isOpen() const;
    PublishResult publish(MESSAGE_HANDLE message, std::chrono::steady_clock::time_point deadline);
};

#endif
