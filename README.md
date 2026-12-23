# Azure uAMQP PHP

PHP binding for Azure uAMQP C (AMQP 1.0) used for Azure Service Bus and other AMQP 1.0-compatible systems.

This directory now uses an automated setup flow driven by `setup.sh`.

## Quick start

Use the installation guide for the full setup details:

- [`INSTALL.md`](./docs/INSTALL.md)

Run the installer from this directory:

```bash
sudo bash setup.sh
```

## What `setup.sh` does

The script automates the complete build and install process:

1. Detects the extension source directory and build location.
2. Reads optional environment variables for PHP and PHP-CPP versions.
3. Creates a temporary `libs-build` directory.
4. Installs required Debian packages.
5. Builds and installs:
   - Azure C Shared Utility
   - Azure uAMQP C
   - PHP-CPP
6. Builds and installs the PHP extension.
7. Enables and verifies the extension in PHP.
8. Cleans up temporary build artifacts.

## Configuration

The supported environment variables and their defaults are documented in [`INSTALL.md`](./docs/INSTALL.md).

## Publishing with a result

`Connection::publishWithResult($resourceName, $message, $timeoutMs = 10000)` sends one AMQP message and returns an array. It uses the message's existing ID or assigns a UUID string on the supplied `Message` so later attempts with that object carry the same ID.

| Field | Meaning |
| --- | --- |
| `transport`, `messageId` | `amqp` and the outgoing message ID. |
| `outcome` | `accepted` for explicit broker acceptance, `not-accepted` for a non-accepting peer disposition, `failed` for a failure before submission, or `unknown` when an attempted delivery lacks a definitive disposition. |
| `disposition`, `publishedCount` | The precise disposition when available, otherwise `null`. The confirmed count is 1 for an accepted send and 0 otherwise. |
| `errorCode`, `errorCondition`, `errorMessage` | An extension error code, a bounded AMQP condition symbol when available, and locally generated error text. Successful results carry `null` in these fields. |

`timeoutMs` is a positive integer in milliseconds, up to 2,147,483,647. A single deadline covers sender opening and the wait for broker acceptance. Blocking system calls and connection teardown can add to elapsed time. Each call makes one attempt. An `unknown` outcome means the broker may already have the message.

`Connection::publish($resourceName, $message)` retains its two arguments and returns void on accepted sends. It throws on unaccepted or unconfirmed sends.

## Bulk publishing with per-message results

`Connection::publishBulkWithResult($resourceName, $messages, $timeoutMs = 10000)` accepts a zero-based list of up to 1,000 `Message` objects. Each object's body and properties make up one AMQP message. Split larger lists across calls. An empty list returns a count of zero and an empty result list without connecting.

```php
$messages = [
    new Azure\uAMQP\Message('{"sequence":1}'),
    new Azure\uAMQP\Message('{"sequence":2}'),
];
$bulk = $connection->publishBulkWithResult('test-queue', $messages);
foreach ($bulk['results'] as $result) {
    printf("%d %s %s\n", $result['inputIndex'], $result['messageId'], $result['outcome']);
}
```

The return array contains `transport`, `publishedCount` for explicitly accepted messages, and `results` in input order. Each item has `inputIndex` and the same fields as a single-publish result. Missing message IDs are assigned on the original objects. Use distinct IDs for distinct logical messages when broker duplicate detection is enabled.

The call opens one sender and waits for each message's disposition before sending the next. One timeout budget covers the whole call's connection setup and dispatch. A definitive rejection leaves earlier results intact and allows subsequent messages while the sender is open. If a timeout or transport failure ends the send, untouched entries are reported as `failed` with `errorCode = not-submitted`. An attempted delivery without a definitive disposition is `unknown` and may already be present on the broker.

## Setting message properties

Set properties on each `Message` before passing it to a single or bulk publish call.

```php
$message = new Azure\uAMQP\Message('{"sequence":1}');
$message->setMessageId('shipment-1');
$message->setCorrelationId('shipment-run-1');
$message->setContentType('application/json');
$message->setSubject('shipment.created');
$message->setApplicationProperty('MessageType', 'S', 'OF001');
$message->setApplicationProperty('Sequence', 'I', 1);
```

Use the corresponding getters to read these fields on a received message. An absent system property returns `null`. Outbound MessageId, CorrelationId and Subject are AMQP strings. ContentType accepts nonempty printable ASCII and uses an AMQP symbol. MessageId takes 1 to 128 characters.

Application property names take nonempty UTF-8 strings. The type code determines the PHP value accepted and its AMQP encoding.

| Code | Value |
| --- | --- |
| `S` | UTF-8 string |
| `B` | Boolean |
| `I` | Signed 32-bit integer |
| `L` | Signed 64-bit integer |
| `T` | Integer timestamp in milliseconds |
| `D` | Finite float or integer encoded as a double |

Setters throw a PHP exception on invalid input and preserve the message's previous properties. String values must fit within 32 KiB and contain no null bytes. The encoded name and value of each application property must fit within 32 KiB. Service Bus applies its total header limit when publishing.

## Receiving safely

`Connection::setCallback($resource, $onMessage, $loop, $maxLinkCredit)` accepts an optional positive
fourth argument. With it, one registration receives at most that many messages; the native
receiver does not replenish the batch. Omitting it keeps the three-argument continuous mode,
which requests another message after settling the previous one.

Return `false` from the message callback to complete the current message and stop. Returning
from the loop or calling `close()` also stops receiving. Already-authorized surplus messages
are released, and shutdown waits up to two seconds for receiver drain plus one second for
the peer's detach response. A failed drain or detach raises an error instead of reporting a
successful close. The native objects remain alive until callbacks finish.

A callback exception abandons its delivery for retry and reaches the PHP caller after cleanup.
Successful callbacks complete deliveries immediately; if processing happens later, use a
durable handoff before returning or make that processing idempotent. This API does not defer
completion to a later application acknowledgement.

Messages retain their bodies and metadata after callbacks. Use the system property getters,
`getDeliveryCount()`, `getApplicationProperties()`, and `getMessageAnnotations()` for correlation.
Individual property/annotation getters accept an optional legacy type argument; without it,
PHP scalar types are preserved. Unsigned values exceeding PHP's integer range are decimal
strings.

With connection debug enabled, `UAMQP_DEBUG_FILE` receives protocol frames and structured
receiver events including timestamps, connection identity, delivery IDs, broker metadata,
stop reasons, and attempted disposition names. A logged disposition attempt is not a broker
confirmation. Event records do not include message bodies.

Version 0.2.5 requires the patched uAMQP library built by `setup.sh`; copying only the extension
onto an older unpatched library is insufficient. The dependency patch and its application
helper are maintained under `patches/` and `scripts/apply-uamqp-patches.sh`. Header dependencies
are tracked by `make`, so changes to native class layouts trigger the necessary rebuilds.

After building in the Docker development environment, run `make test test-credit`,
`php tests/message-metadata-test.php`, and `bash scripts/run-e2e.sh`. The broker regression uses
only the local emulator and verifies repeated batches of 1, 2, and 10, early stops, exceptions,
message identity, and an empty dead-letter queue. It also checks bodies and properties on all
100 messages delivered from two bulk calls.

## Releasing

Edit [VERSION](VERSION) to change the extension and Debian package version together. See the
[release guide](docs/RELEASING.md) for verification and tagging steps.

## Notes

- Run the script with `sudo` or as `root` because it installs packages and writes to system directories.
- The script is intended for Debian-based environments.
- The old manual build instructions have been replaced by the automated setup script.
