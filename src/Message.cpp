#include "Message.h"
#include "AmqpValueBodyDecoder.h"
#include "AmqpValueDecoder.h"
#include "Utf8.h"
#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <uuid/uuid.h>

static constexpr size_t maxPropertyBytes = 32 * 1024;
static constexpr size_t maxMessageIdCharacters = 128;
using OwnedProperties = std::unique_ptr<std::remove_pointer<PROPERTIES_HANDLE>::type, decltype(&properties_destroy)>;

static const char* body_type_name(MESSAGE_BODY_TYPE body_type)
{
    switch (body_type) {
        case MESSAGE_BODY_TYPE_NONE: return "none";
        case MESSAGE_BODY_TYPE_DATA: return "data";
        case MESSAGE_BODY_TYPE_VALUE: return "value";
        case MESSAGE_BODY_TYPE_SEQUENCE: return "sequence";
        default: return "unknown";
    }
}

static std::string decode_amqp_value_body_checked(AMQP_VALUE value)
{
    try {
        return decode_amqp_value_body(value);
    } catch (const std::exception &error) {
        throw Php::Exception(error.what());
    }
}

static Php::Value to_php_value(const DecodedAmqpValue &value)
{
    switch (value.type) {
        case DecodedAmqpValue::Type::Null: return Php::Value();
        case DecodedAmqpValue::Type::Boolean: return value.boolean;
        case DecodedAmqpValue::Type::Integer: return value.integer;
        case DecodedAmqpValue::Type::Double: return value.number;
        case DecodedAmqpValue::Type::String: return value.text;
        case DecodedAmqpValue::Type::Map: {
            Php::Value result = Php::Array();
            for (const auto &item : value.map) {
                result[item.first] = to_php_value(item.second);
            }
            return result;
        }
        case DecodedAmqpValue::Type::List: {
            Php::Value result = Php::Array();
            int index = 0;
            for (const auto &item : value.list) {
                result[index++] = to_php_value(item);
            }
            return result;
        }
    }
    throw Php::Exception("Unsupported decoded AMQP metadata type");
}

static Php::Value decode_metadata(AMQP_VALUE value)
{
    try {
        return to_php_value(decode_amqp_value(value));
    } catch (const std::exception &error) {
        throw Php::Exception(error.what());
    }
}

static OwnedAmqpValue get_metadata(MESSAGE_HANDLE message, bool annotation)
{
    AMQP_VALUE value = NULL;
    const int result = annotation ? message_get_message_annotations(message, &value)
        : message_get_application_properties(message, &value);
    if (result != 0) {
        throw Php::Exception("Could not read AMQP message metadata");
    }
    return OwnedAmqpValue(value, amqpvalue_destroy);
}

static AMQP_VALUE get_metadata_map(AMQP_VALUE value)
{
    unsigned int depth = 0;
    while (value != NULL && amqpvalue_get_type(value) == AMQP_TYPE_DESCRIBED && depth++ < 32) {
        value = amqpvalue_get_inplace_described_value(value);
    }
    if (value == NULL || amqpvalue_get_type(value) != AMQP_TYPE_MAP) {
        throw Php::Exception("AMQP message metadata must contain a map");
    }
    return value;
}

// uAMQP's clone increments a reference count. Copy the container before changing
// an entry so setters do not change another PHP clone or the borrowed delivery.
static OwnedAmqpValue copy_metadata_container(AMQP_VALUE source, AMQP_VALUE replacedKey = NULL)
{
    const bool map = amqpvalue_get_type(source) == AMQP_TYPE_MAP;
    uint32_t count = 0;
    if ((map ? amqpvalue_get_map_pair_count(source, &count)
        : amqpvalue_get_composite_item_count(source, &count)) != 0) {
        throw Php::Exception("Could not read AMQP metadata container");
    }
    OwnedAmqpValue result(map ? amqpvalue_create_map()
        : amqpvalue_create_composite(amqpvalue_get_inplace_descriptor(source), count), amqpvalue_destroy);
    if (!result) {
        throw Php::Exception("Could not copy AMQP metadata container");
    }
    for (uint32_t index = 0; index < count; ++index) {
        int status;
        if (map) {
            AMQP_VALUE key = NULL;
            AMQP_VALUE value = NULL;
            if (amqpvalue_get_map_key_value_pair(source, index, &key, &value) != 0) {
                throw Php::Exception("Could not read AMQP metadata entry");
            }
            OwnedAmqpValue ownedKey(key, amqpvalue_destroy);
            OwnedAmqpValue ownedValue(value, amqpvalue_destroy);
            if (replacedKey != NULL && amqpvalue_are_equal(key, replacedKey)) {
                continue;
            }
            status = amqpvalue_set_map_value(result.get(), key, value);
        } else {
            status = amqpvalue_set_composite_item(result.get(), index,
                amqpvalue_get_composite_item_in_place(source, index));
        }
        if (status != 0) {
            throw Php::Exception("Could not copy AMQP metadata entry");
        }
    }
    return result;
}

static void validate_property_text(const std::string &value, const char *field)
{
    if (value.size() > maxPropertyBytes) {
        throw Php::Exception(std::string(field) + " must not exceed 32 KiB");
    }
    for (size_t offset = 0; offset < value.size();) {
        const size_t length = utf8_sequence_length(value, offset);
        if (length == 0 || value[offset] == '\0') {
            throw Php::Exception(std::string(field) + " must be valid UTF-8 without null bytes");
        }
        offset += length;
    }
}

static std::string system_property_argument(const Php::Parameters &params, const char *field)
{
    if (params.empty() || !params[0].isString()) {
        throw Php::Exception(std::string(field) + " must be a string");
    }
    const std::string value = params[0].stringValue();
    validate_property_text(value, field);
    return value;
}

static OwnedProperties get_message_properties(MESSAGE_HANDLE message)
{
    PROPERTIES_HANDLE properties = nullptr;
    if (message_get_properties(message, &properties) != 0) {
        throw Php::Exception("Could not read AMQP message properties");
    }
    return OwnedProperties(properties, properties_destroy);
}

static OwnedProperties copy_message_properties(MESSAGE_HANDLE message)
{
    auto properties = get_message_properties(message);
    if (!properties) {
        return OwnedProperties(properties_create(), properties_destroy);
    }

    OwnedAmqpValue section(amqpvalue_create_properties(properties.get()), amqpvalue_destroy);
    if (!section) {
        throw Php::Exception("Could not read AMQP properties section");
    }
    OwnedAmqpValue updated = copy_metadata_container(section.get());
    PROPERTIES_HANDLE independent = nullptr;
    if (amqpvalue_get_properties(updated.get(), &independent) != 0) {
        throw Php::Exception("Could not copy AMQP message properties");
    }
    return OwnedProperties(independent, properties_destroy);
}

static Php::Value read_property_value(AMQP_VALUE value)
{
    return value == nullptr ? Php::Value() : decode_metadata(value);
}

static Php::Value read_property_value(const char *value)
{
    return value == nullptr ? Php::Value() : Php::Value(value);
}

template<typename Value>
static Php::Value read_system_property(MESSAGE_HANDLE message, int (*get)(PROPERTIES_HANDLE, Value *))
{
    auto properties = get_message_properties(message);
    Value value = nullptr;
    if (!properties || get(properties.get(), &value) != 0) {
        return Php::Value();
    }
    return read_property_value(value);
}

template<typename Value>
static void store_system_property(MESSAGE_HANDLE message, int (*set)(PROPERTIES_HANDLE, Value),
                                  Value value, const char *field)
{
    auto properties = copy_message_properties(message);
    if (!properties || set(properties.get(), value) != 0 || message_set_properties(message, properties.get()) != 0) {
        throw Php::Exception(std::string("Could not set AMQP ") + field);
    }
}

static Php::Value apply_requested_type(Php::Value value, Php::Parameters &params)
{
    if (value.isNull() || params.size() < 2 || params[1].stringValue().empty()) {
        return value;
    }
    const std::string type = params[1].stringValue();
    if (type == "I" || type == "T" || type == "L") {
        return value.numericValue();
    }
    if (type == "S") {
        return value.stringValue();
    }
    if (type == "D") {
        return value.floatValue();
    }
    if (type == "B") {
        return value.boolValue();
    }
    throw Php::Exception("Unsupported AMQP metadata type; expected I, S, T, D, L or B");
}

static void set_metadata(MESSAGE_HANDLE message, bool annotation, Php::Parameters &params)
{
    if (!annotation && (params.size() < 3 || !params[0].isString() || !params[1].isString())) {
        throw Php::Exception("Application properties require a string name, type, and matching value");
    }
    const std::string key = params[0].stringValue();
    if (!annotation) {
        if (key.empty()) {
            throw Php::Exception("Application property names must be nonempty");
        }
        validate_property_text(key, "Application property name");
    }
    OwnedAmqpValue name(annotation ? amqpvalue_create_symbol(key.c_str())
        : amqpvalue_create_string(key.c_str()), amqpvalue_destroy);
    OwnedAmqpValue value(nullptr, amqpvalue_destroy);
    const std::string type = params[1].stringValue();
    const auto &input = params[2];
    if (type == "I") {
        if (!annotation && (!input.isNumeric() || input.numericValue() < std::numeric_limits<int32_t>::min() ||
                            input.numericValue() > std::numeric_limits<int32_t>::max())) {
            throw Php::Exception("An I application property requires a signed 32-bit integer");
        }
        value.reset(amqpvalue_create_int(static_cast<int32_t>(input)));
    } else if (type == "S") {
        if (!annotation && !input.isString()) {
            throw Php::Exception("An S application property requires a string");
        }
        const std::string text = input.stringValue();
        if (!annotation) {
            validate_property_text(text, "Application property value");
        }
        value.reset(amqpvalue_create_string(text.c_str()));
    } else if (type == "T") {
        if (!annotation && !input.isNumeric()) {
            throw Php::Exception("A T application property requires an integer timestamp in milliseconds");
        }
        value.reset(amqpvalue_create_timestamp(static_cast<int64_t>(input)));
    } else if (type == "D") {
        if (!annotation && ((!input.isFloat() && !input.isNumeric()) || !std::isfinite(input.floatValue()))) {
            throw Php::Exception("A D application property requires a finite number");
        }
        value.reset(amqpvalue_create_double(static_cast<double>(input)));
    } else if (type == "L") {
        if (!annotation && !input.isNumeric()) {
            throw Php::Exception("An L application property requires a signed 64-bit integer");
        }
        value.reset(amqpvalue_create_long(static_cast<int64_t>(input)));
    } else if (type == "B") {
        if (!annotation && !input.isBool()) {
            throw Php::Exception("A B application property requires a boolean");
        }
        value.reset(amqpvalue_create_boolean(input.boolValue()));
    } else {
        throw Php::Exception("Unsupported AMQP metadata type; expected I, S, T, D, L or B");
    }
    if (!name || !value) {
        throw Php::Exception("Could not create AMQP message metadata");
    }
    if (!annotation) {
        size_t nameSize = 0;
        size_t valueSize = 0;
        if (amqpvalue_get_encoded_size(name.get(), &nameSize) != 0 ||
            amqpvalue_get_encoded_size(value.get(), &valueSize) != 0) {
            throw Php::Exception("Could not determine encoded application property size");
        }
        if (nameSize + valueSize > maxPropertyBytes) {
            throw Php::Exception("Encoded application property name and value must not exceed 32 KiB");
        }
    }

    OwnedAmqpValue metadata = get_metadata(message, annotation);
    if (!metadata) {
        metadata.reset(amqpvalue_create_map());
    }
    OwnedAmqpValue updatedMap = copy_metadata_container(get_metadata_map(metadata.get()), name.get());
    AMQP_VALUE map = updatedMap.get();
    if (amqpvalue_set_map_value(map, name.get(), value.get()) != 0) {
        throw Php::Exception("Could not set AMQP message metadata");
    }
    // The sender wraps application properties itself, but encodes annotations as
    // supplied. Keep exactly one annotations section around the underlying map.
    OwnedAmqpValue section(annotation ? amqpvalue_create_message_annotations(map) : NULL, amqpvalue_destroy);
    if (annotation && !section) {
        throw Php::Exception("Could not create AMQP message annotations section");
    }
    const int result = annotation ? message_set_message_annotations(message, section.get())
        : message_set_application_properties(message, map);
    if (result != 0) {
        throw Php::Exception("Could not store AMQP message metadata");
    }
}

Message::Message() :
    message(NULL),
    binary_data{}
{
    message = message_create();
    if (message == NULL) {
        throw Php::Exception("Could not create AMQP message");
    }
}

Message::~Message()
{
    if (message != NULL) {
        message_destroy(message);
    }
}

Message::Message(const Message &other) : Message()
{
    setMessageHandler(other.message);
}

void Message::__construct(Php::Parameters &params)
{
    setBody(params[0].stringValue());
}

Php::Value Message::getBody()
{
    if (bodyDecoded) {
        return body;
    }
    if (message == NULL) {
        throw Php::Exception("Message body is not available");
    }

    MESSAGE_BODY_TYPE body_type = MESSAGE_BODY_TYPE_NONE;
    if (message_get_body_type(message, &body_type) != 0) {
        throw Php::Exception("Could not determine AMQP message body type");
    }

    body.clear();
    binary_data = {};

    switch (body_type) {
        case MESSAGE_BODY_TYPE_NONE:
            break;
        case MESSAGE_BODY_TYPE_DATA: {
            size_t data_count = 0;
            if (message_get_body_amqp_data_count(message, &data_count) != 0) {
                throw Php::Exception("Could not determine AMQP data body count");
            }
            for (size_t index = 0; index < data_count; ++index) {
                BINARY_DATA data = {};
                if (message_get_body_amqp_data_in_place(message, index, &data) != 0) {
                    throw Php::Exception("Could not decode AMQP data message body");
                }
                if (data.bytes != NULL && data.length > 0) {
                    body.append(reinterpret_cast<const char*>(data.bytes), data.length);
                }
            }
            break;
        }
        case MESSAGE_BODY_TYPE_VALUE: {
            AMQP_VALUE value = NULL;
            if (message_get_body_amqp_value_in_place(message, &value) != 0 || value == NULL) {
                throw Php::Exception("Could not decode AMQP value message body");
            }
            body = decode_amqp_value_body_checked(value);
            break;
        }
        case MESSAGE_BODY_TYPE_SEQUENCE: {
            size_t sequence_count = 0;
            if (message_get_body_amqp_sequence_count(message, &sequence_count) != 0) {
                throw Php::Exception("Could not determine AMQP sequence body count");
            }
            for (size_t index = 0; index < sequence_count; ++index) {
                AMQP_VALUE sequence = NULL;
                if (message_get_body_amqp_sequence_in_place(message, index, &sequence) != 0 ||
                    sequence == NULL) {
                    throw Php::Exception("Could not decode AMQP sequence message body");
                }
                if (index > 0) {
                    body += "\n";
                }
                body += decode_amqp_value_body_checked(sequence);
            }
            break;
        }
        default:
            throw Php::Exception("Unsupported AMQP message body type");
    }

    bodyDecoded = true;
    return body;
}

Php::Value Message::getBodyType()
{
    if (message == NULL) {
        throw Php::Exception("Message body type is not available");
    }

    MESSAGE_BODY_TYPE body_type = MESSAGE_BODY_TYPE_NONE;
    if (message_get_body_type(message, &body_type) != 0) {
        throw Php::Exception("Could not determine AMQP message body type");
    }

    return body_type_name(body_type);
}

void Message::setBody(std::string body)
{
    this->body = body;
    bodyDecoded = true;

    bodyBytes.assign(body.begin(), body.end());
    binary_data.bytes = bodyBytes.empty() ? NULL : bodyBytes.data();
    binary_data.length = bodyBytes.size();
    message_add_body_amqp_data(message, binary_data);
}

Php::Value Message::getApplicationProperty(Php::Parameters &params)
{
    Php::Value values = getApplicationProperties();
    return apply_requested_type(values[params[0].stringValue()], params);
}

Php::Value Message::getApplicationProperties()
{
    OwnedAmqpValue value = get_metadata(message, false);
    return value ? decode_metadata(value.get()) : Php::Array();
}

Php::Value Message::getMessageAnnotation(Php::Parameters &params)
{
    Php::Value values = getMessageAnnotations();
    return apply_requested_type(values[params[0].stringValue()], params);
}

Php::Value Message::getMessageAnnotations()
{
    OwnedAmqpValue value = get_metadata(message, true);
    return value ? decode_metadata(value.get()) : Php::Array();
}

Php::Value Message::getMessageId()
{
    return read_system_property(message, properties_get_message_id);
}

void Message::setMessageId(Php::Parameters &params)
{
    const std::string value = system_property_argument(params, "MessageId");
    const auto characters = std::count_if(value.begin(), value.end(), [](unsigned char byte) {
        return (byte & 0xc0) != 0x80;
    });
    if (characters == 0 || static_cast<size_t>(characters) > maxMessageIdCharacters) {
        throw Php::Exception("MessageId must contain 1 to 128 characters");
    }
    setMessageIdString(value);
}

Php::Value Message::getCorrelationId()
{
    return read_system_property(message, properties_get_correlation_id);
}

void Message::setCorrelationId(Php::Parameters &params)
{
    const auto value = system_property_argument(params, "CorrelationId");
    OwnedAmqpValue id(amqpvalue_create_string(value.c_str()), amqpvalue_destroy);
    if (!id) {
        throw Php::Exception("Could not encode the AMQP CorrelationId");
    }
    store_system_property(message, properties_set_correlation_id, id.get(), "CorrelationId");
}

Php::Value Message::getContentType()
{
    return read_system_property(message, properties_get_content_type);
}

void Message::setContentType(Php::Parameters &params)
{
    const auto value = system_property_argument(params, "ContentType");
    if (value.empty() || !std::all_of(value.begin(), value.end(), [](unsigned char byte) {
            return byte >= 0x20 && byte <= 0x7e;
        })) {
        throw Php::Exception("ContentType must contain nonempty printable ASCII");
    }
    store_system_property(message, properties_set_content_type, value.c_str(), "ContentType");
}

Php::Value Message::getSubject()
{
    return read_system_property(message, properties_get_subject);
}

void Message::setSubject(Php::Parameters &params)
{
    const auto value = system_property_argument(params, "Subject");
    store_system_property(message, properties_set_subject, value.c_str(), "Subject");
}

Php::Value Message::ensureMessageId()
{
    Php::Value id = getMessageId();
    if (!id.isNull()) {
        return id;
    }
    uuid_t generated;
    char text[37];
    uuid_generate_random(generated);
    uuid_unparse_lower(generated, text);
    setMessageIdString(text);
    return std::string(text);
}

void Message::setMessageIdString(const std::string &value)
{
    OwnedAmqpValue id(amqpvalue_create_string(value.c_str()), amqpvalue_destroy);
    if (!id) {
        throw Php::Exception("Could not encode the AMQP MessageId");
    }
    store_system_property(message, properties_set_message_id, id.get(), "MessageId");
}

Php::Value Message::getDeliveryCount()
{
    HEADER_HANDLE header = NULL;
    if (message_get_header(message, &header) != 0) {
        throw Php::Exception("Could not read AMQP message header");
    }
    std::unique_ptr<std::remove_pointer<HEADER_HANDLE>::type, decltype(&header_destroy)>
        ownedHeader(header, header_destroy);
    uint32_t count = 0;
    if (header != NULL && header_get_delivery_count(header, &count) != 0) {
        throw Php::Exception("Could not read AMQP message delivery count");
    }
    return static_cast<int64_t>(count);
}

void Message::setApplicationProperty(Php::Parameters &params)
{
    set_metadata(message, false, params);
}

void Message::setMessageAnnotation(Php::Parameters &params)
{
    set_metadata(message, true, params);
}

MESSAGE_HANDLE Message::getMessageHandler()
{
    return message;
}

void Message::setMessageHandler(MESSAGE_HANDLE message)
{
    MESSAGE_HANDLE clone = message_clone(message);
    if (clone == NULL) {
        throw Php::Exception("Could not retain received AMQP message");
    }
    message_destroy(this->message);
    this->message = clone;
    body.clear();
    bodyDecoded = false;
    binary_data = {};
}
