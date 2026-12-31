# Changelog

Changes to the Azure uAMQP PHP extension. Dated entries use the commit dates of the release tags. See the [release guide](docs/RELEASING.md) for versioning and packaging.

## 0.2.9

- Added `Connection::publishWithResult()` for single-message sends with a stable message ID, the AMQP outcome, the confirmed publish count, and failure details.
- Added `Connection::publishBulkWithResult()` for up to 1,000 messages per call. It reuses one sender link and returns an ordered result for each message.
- Added AMQP `CorrelationId`, `ContentType`, and `Subject` getters and setters. Each message can carry its own properties in a bulk send.
- Tightened validation for message IDs and typed application properties. Pass values of the declared PHP type. For example, an integer property requires an integer value.
- Updated `Connection::publish()` to throw when the broker rejects a message or acceptance cannot be confirmed.
- Pinned the Azure uAMQP C revision and its submodules for fresh builds so the receiver-credit patch applies to the tested source.
- Moved native sources into `src/` and added a PHP module-load check to the Service Bus emulator workflow.

## 0.2.6 - 2026-09-09

- Fixed the Debian package workflow by disabling the unused Chrome APT repository before updating package lists.

## 0.2.5 - 2026-09-09

- Fixed decoding of binary AMQP value bodies so PHP receives the original bytes, including embedded nulls.
- Added bounded receiver credit and improved receiver shutdown to release deliveries left over after an early stop. Requires the patched uAMQP library installed by `setup.sh`.
- Exposed message IDs, delivery counts, and typed metadata in PHP. Messages retained by callers keep their bodies and metadata after receive callbacks return.
- Centralized the extension, Debian package, and release tag version in [`VERSION`](VERSION).

## 0.2.4 - 2026-08-17

- Updated the Debian package version to 0.2.4.

## 0.2.3 - 2026-08-14

- Added support for AMQP data, value, and sequence bodies and exposed the body type through `Message::getBodyType()`.
- Added optional connection debug logging to a file through `UAMQP_DEBUG_FILE`.

## 0.2.1 - 2026-07-02

- Allowed message callbacks to stop receiving by returning `false` and exposed `Connection::wasCloseRequested()`.
- Added an uninstall script.

## 0.2.0 / 0.1.4 - 2026-06-23

Both tags point to the same commit.

- Fixed runtime library linking and bundled the required shared libraries in the Debian package.

## 0.1.3 - 2026-06-19

- Added the missing PHP APT repository to the Ubuntu package build workflow.

## 0.1.2 - 2026-06-19

- Added missing build dependencies to the Debian package workflow.

## 0.1.1 - 2026-06-19

- Added Debian packaging for Docker installations and moved end-to-end CI to Ubuntu 22.04.

## 0.1.0 - 2026-06-18

- First tagged version of the PHP bindings for AMQP 1.0 publishing and receiving, with end-to-end tests against the Azure Service Bus emulator.
