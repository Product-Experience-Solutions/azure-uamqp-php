#include "Producer.h"
#include "AmqpValueDecoder.h"
#include "Connection.h"
#include "Session.h"
#include <cstring>
#include <thread>

namespace
{
    using Clock = std::chrono::steady_clock;

    AMQP_VALUE firstListItem(AMQP_VALUE value) noexcept
    {
        uint32_t count = 0;
        if (value == nullptr || amqpvalue_get_type(value) != AMQP_TYPE_LIST ||
            amqpvalue_get_list_item_count(value, &count) != 0 || count == 0) {
            return nullptr;
        }
        return amqpvalue_get_list_item_in_place(value, 0);
    }

    const char *rejectionCondition(AMQP_VALUE deliveryState) noexcept
    {
        // uAMQP supplies the outcome's inner list. A leading AMQP error
        // identifies a standard rejected outcome with an error attached.
        AMQP_VALUE error = firstListItem(deliveryState);
        if (error == nullptr || (amqpvalue_get_type(error) != AMQP_TYPE_DESCRIBED &&
                                 amqpvalue_get_type(error) != AMQP_TYPE_COMPOSITE)) {
            return nullptr;
        }
        AMQP_VALUE descriptor = amqpvalue_get_inplace_descriptor(error);
        if (descriptor == nullptr || !is_error_type_by_descriptor(descriptor)) {
            return nullptr;
        }
        AMQP_VALUE conditionValue = firstListItem(amqpvalue_get_inplace_described_value(error));
        const char *condition = nullptr;
        if (conditionValue != nullptr && amqpvalue_get_type(conditionValue) == AMQP_TYPE_SYMBOL) {
            amqpvalue_get_symbol(conditionValue, &condition);
        }
        return condition;
    }
}

Producer::Producer(Session &session, const std::string &resourceName)
    : session(session), resourceName(resourceName)
{
}

Producer::~Producer()
{
    if (connectionCloseSubscription != nullptr) {
        connection_unsubscribe_on_connection_close_received(connectionCloseSubscription);
    }
    // Destroy the sender while this context and its link are still alive.
    // uAMQP can invoke a pending send's callback during sender destruction.
    if (sender != nullptr) {
        messagesender_destroy(sender);
    }
    if (link != nullptr) {
        link_destroy(link);
    }
}

void Producer::rememberCondition(char (&destination)[129], const char *condition) noexcept
{
    if (condition == nullptr || destination[0] != '\0') {
        return;
    }
    size_t length = 0;
    for (; length < sizeof(destination) && condition[length] != '\0'; ++length) {
        const char c = condition[length];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == ':' || c == '-' || c == '_' || c == '.')) {
            return;
        }
    }
    if (length > 0 && length < sizeof(destination)) {
        std::memcpy(destination, condition, length + 1);
    }
}

void Producer::onSendComplete(void *context, MESSAGE_SEND_RESULT result, AMQP_VALUE deliveryState) noexcept
{
    auto &producer = *static_cast<Producer *>(context);
    if (producer.sendCompleted) {
        return;
    }
    producer.sendCompleted = true;
    producer.sendResult = result;
    producer.hasPeerDisposition = deliveryState != nullptr;
    if (result == MESSAGE_SEND_ERROR && deliveryState != nullptr) {
        const char *condition = rejectionCondition(deliveryState);
        producer.rejected = condition != nullptr;
        rememberCondition(producer.sendErrorCondition, condition);
    }
}

void Producer::onSenderState(void *context, MESSAGE_SENDER_STATE state, MESSAGE_SENDER_STATE) noexcept
{
    static_cast<Producer *>(context)->senderState = state;
}

void Producer::onLinkDetach(void *context, ERROR_HANDLE error) noexcept
{
    auto &producer = *static_cast<Producer *>(context);
    producer.linkDetached = true;
    const char *condition = nullptr;
    if (error != nullptr && error_get_condition(error, &condition) == 0) {
        rememberCondition(producer.transportErrorCondition, condition);
    }
}

void Producer::onConnectionClose(void *context, ERROR_HANDLE error) noexcept
{
    auto &producer = *static_cast<Producer *>(context);
    producer.connectionClosed = true;
    const char *condition = nullptr;
    if (error != nullptr && error_get_condition(error, &condition) == 0) {
        rememberCondition(producer.transportErrorCondition, condition);
    }
}

PublishResult Producer::failure(bool submitted, const char *code, const char *message) const
{
    return {submitted ? PublishOutcome::Unknown : PublishOutcome::Failed, nullptr, code, transportErrorCondition, message};
}

const char *Producer::configureSender()
{
    Connection &connection = *session.getConnection();
    {
        OwnedAmqpValue source(messaging_create_source("ingress"), amqpvalue_destroy);
        OwnedAmqpValue target(messaging_create_target(("amqps://" + connection.getHost() + "/" + resourceName).c_str()),
                              amqpvalue_destroy);
        if (source && target) {
            link = link_create(session.getSessionHandler(), "sender-link", role_sender, source.get(), target.get());
        }
    }
    if (link == nullptr || link_set_snd_settle_mode(link, sender_settle_mode_unsettled) != 0 ||
        link_set_max_message_size(link, 65536) != 0 ||
        link_subscribe_on_link_detach_received(link, onLinkDetach, this) == nullptr) {
        return "Could not configure AMQP sender link";
    }
    connectionCloseSubscription =
        connection_subscribe_on_connection_close_received(connection.getConnectionHandler(), onConnectionClose, this);
    if (connectionCloseSubscription == nullptr) {
        return "Could not observe AMQP connection closure";
    }
    sender = messagesender_create(link, onSenderState, this);
    if (sender == nullptr) {
        return "Could not create AMQP message sender";
    }
    if (connection.isDebugOn()) {
        messagesender_set_trace(sender, true);
    }
    return nullptr;
}

bool Producer::isOpen() const
{
    return senderState == MESSAGE_SENDER_STATE_OPEN && !linkDetached && !connectionClosed &&
           !session.getConnection()->hasConnectionFailed();
}

PublishResult Producer::publish(MESSAGE_HANDLE message, Clock::time_point deadline)
{
    // Reuse is allowed only after the previous send's disposition callback has returned.
    sendCompleted = false;
    hasPeerDisposition = false;
    rejected = false;
    sendErrorCondition[0] = '\0';

    if (sender == nullptr) {
        const char *setupError = configureSender();
        if (setupError != nullptr) {
            return failure(false, "sender-setup-failed", setupError);
        }
        if (messagesender_open(sender) != 0) {
            return failure(false, "sender-open-failed", "Could not open AMQP message sender");
        }
    }

    Connection &connection = *session.getConnection();
    bool submitted = false;
    for (;;) {
        if (sendCompleted && hasPeerDisposition) {
            if (sendResult == MESSAGE_SEND_OK) {
                return {PublishOutcome::Accepted, "accepted", nullptr, "", ""};
            }
            if (sendResult == MESSAGE_SEND_ERROR) {
                return {PublishOutcome::NotAccepted, rejected ? "rejected" : nullptr, "not-accepted",
                        sendErrorCondition, "The AMQP peer did not accept the message"};
            }
        }
        if (linkDetached) {
            return failure(submitted, "link-detached", "The AMQP sender link detached before the outcome was confirmed");
        }
        if (connectionClosed || connection.hasConnectionFailed()) {
            return failure(submitted, "connection-closed", "The AMQP connection closed before the outcome was confirmed");
        }
        if (senderState == MESSAGE_SENDER_STATE_ERROR || senderState == MESSAGE_SENDER_STATE_IDLE) {
            return failure(submitted, "sender-error", "The AMQP sender stopped before the outcome was confirmed");
        }

        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining.count() <= 0 || (sendCompleted && sendResult == MESSAGE_SEND_TIMEOUT)) {
            if (submitted) {
                return failure(true, "timeout", "Timed out waiting for AMQP acceptance");
            }
            return failure(false, "timeout", senderState == MESSAGE_SENDER_STATE_OPEN
                ? "Timed out before submitting the AMQP message" : "Timed out opening the AMQP sender");
        }
        if (sendCompleted) {
            return failure(submitted, "unconfirmed", "The AMQP send ended without a broker disposition");
        }
        if (!submitted && senderState == MESSAGE_SENDER_STATE_OPEN) {
            submitted = true;
            if (messagesender_send_async(sender, message, onSendComplete, this, remaining.count()) == nullptr &&
                !sendCompleted) {
                return failure(true, "submit-failed", "Could not submit the message to the AMQP sender");
            }
            continue;
        }

        const auto previousState = senderState;
        connection.doWork();
        if (!sendCompleted && senderState == previousState && !linkDetached && !connectionClosed &&
            !connection.hasConnectionFailed()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}
