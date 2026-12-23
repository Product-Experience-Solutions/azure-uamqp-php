"""Exercise the PHP publisher against an isolated peer with fixed AMQP outcomes."""

import json
import select
import socket
import struct
import subprocess
import time


AMQP_HEADER = b"AMQP\x00\x01\x00\x00"
SASL_HEADER = b"AMQP\x03\x01\x00\x00"
NULL = b"\x40"
TRUE = b"\x41"
TEST_WAIT_SECONDS = 5
REJECTION_CONDITIONS = {
    "reject": "amqp:unauthorized-access",
    "throttle": "com.microsoft:server-busy",
    "size": "amqp:link:message-size-exceeded",
}


def described(code, *fields):
    payload = b"".join(fields)
    encoded_list = bytes((0xC0, len(payload) + 1, len(fields))) + payload if fields else b"\x45"
    return bytes((0, 0x53, code)) + encoded_list


def text(value, kind=0xA1):
    return bytes((kind, len(value))) + value


def uint(value):
    return b"\x70" + struct.pack("!I", value)


def send(peer, channel, code, *fields, frame_type=0):
    payload = described(code, *fields)
    peer.sendall(struct.pack("!IBBH", 8 + len(payload), 2, frame_type, channel) + payload)


def read_exact(reader, size):
    data = reader.read(size)
    if len(data) != size:
        raise EOFError(f"AMQP connection closed while reading {size} bytes")
    return data


def read_frame(reader):
    length, offset, _, channel = struct.unpack("!IBBH", read_exact(reader, 8))
    return channel, read_exact(reader, length - 8)[offset * 4 - 8:]


def expect(reader, code):
    while True:
        channel, payload = read_frame(reader)
        if payload[:3] == bytes((0, 0x53, code)):
            return channel, payload
        if payload and payload[:3] != b"\x00\x53\x13":
            raise AssertionError(f"Expected AMQP performative {code:#x}, got {payload[:3].hex()}")


def read_uint(data, offset):
    kind = data[offset]
    if kind == 0x43:
        return 0, offset + 1
    if kind == 0x52:
        return data[offset + 1], offset + 2
    if kind == 0x70:
        return struct.unpack_from("!I", data, offset + 1)[0], offset + 5
    raise AssertionError(f"Unexpected AMQP uint format {kind:#x}")


def open_sender(peer, reader, credit):
    assert read_exact(reader, 8) == AMQP_HEADER
    peer.sendall(AMQP_HEADER)
    expect(reader, 0x10)  # OPEN
    send(peer, 0, 0x10, text(b"publish-test-peer"))
    channel, _ = expect(reader, 0x11)  # BEGIN
    send(peer, channel, 0x11, b"\x60" + struct.pack("!H", channel), uint(0), uint(4096), uint(4096))
    expect(reader, 0x12)  # ATTACH
    send(peer, channel, 0x12, text(b"sender-link"), uint(0), TRUE, b"\x50\x00", b"\x50\x00",
         NULL, NULL, NULL, NULL, NULL, b"\x80" + struct.pack("!Q", 262144))
    send(peer, channel, 0x13, uint(0), uint(4096), uint(0), uint(4096), uint(0), uint(0), uint(credit))
    return channel


def send_disposition(peer, channel, transfer, outcome):
    # The first two fields of TRANSFER are the handle and delivery ID.
    _, offset = read_uint(transfer, {0xC0: 6, 0xD0: 12}[transfer[3]])
    delivery, _ = read_uint(transfer, offset)
    if outcome in REJECTION_CONDITIONS:
        condition = REJECTION_CONDITIONS[outcome].encode("ascii")
        error = described(0x1D, text(condition, 0xA3), text(b"synthetic peer detail"))
        state = described(0x25, error)
    else:
        state = described({"accept": 0x24, "release": 0x26}[outcome])
    send(peer, channel, 0x15, TRUE, uint(delivery), NULL, TRUE, state)


def wait_for_detach(reader):
    try:
        expect(reader, 0x16)  # DETACH
    except EOFError:
        pass


def exchange(peer, outcome):
    with peer.makefile("rb") as reader:
        if outcome == "sasl-reject":
            assert read_exact(reader, 8) == SASL_HEADER
            peer.sendall(SASL_HEADER)
            send(peer, 0, 0x40, b"\xe0\x08\x01\xa3\x05PLAIN", frame_type=1)  # SASL-MECHANISMS
            expect(reader, 0x41)  # SASL-INIT
            send(peer, 0, 0x44, b"\x50\x01", frame_type=1)  # SASL-OUTCOME: authentication failure
            assert reader.read(1) == b""
            return b""
        if outcome == "opening-timeout":
            assert read_exact(reader, 8) == AMQP_HEADER
            while True:
                try:
                    _, payload = read_frame(reader)
                except EOFError:
                    return b""
                assert payload[:3] != b"\x00\x53\x14", "Transfer sent before the peer opened the link"
        channel = open_sender(peer, reader, 1)
        _, transfer = expect(reader, 0x14)  # TRANSFER

        if outcome == "disconnect":
            return transfer
        if outcome != "timeout":
            send_disposition(peer, channel, transfer, outcome)
        wait_for_detach(reader)
        return transfer


PHP_CLIENT = r"""
[$script, $port, $mode] = $argv;
$name = $mode === 'auth' ? 'synthetic-user' : '';
$key = $mode === 'auth' ? 'synthetic-key' : '';
$connection = new Azure\uAMQP\Connection('127.0.0.1', (int) $port, false, $name, $key);
$message = new Azure\uAMQP\Message('synthetic payload');
if ($mode === 'legacy') {
    try {
        $result = $connection->publish('publish-test', $message);
    } catch (Throwable $error) {
        echo 'RESULT=' . json_encode($error->getMessage(), JSON_THROW_ON_ERROR) . PHP_EOL;
        exit(0);
    }
    echo 'RESULT=' . json_encode([$result, $message->getMessageId()], JSON_THROW_ON_ERROR) . PHP_EOL;
    exit(0);
}
function checkInvalidArgument(callable $call, string $reason = ''): void {
    try {
        $call();
    } catch (Throwable $error) {
        if (str_contains($error->getMessage(), $reason)) {
            return;
        }
        throw $error;
    }
    throw new LogicException('Invalid publish argument was accepted');
}
if ($mode === 'bulk-preflight') {
    $overLimit = [$message];
    for ($index = 0; $index < 1000; ++$index) {
        $overLimit[] = new Azure\uAMQP\Message('limit fixture');
    }
    foreach ([[null], [new stdClass()], [1 => $message], ['name' => $message], [$message, null], $overLimit]
             as $invalidMessages) {
        checkInvalidArgument(fn () => $connection->publishBulkWithResult('publish-test', $invalidMessages, 50));
    }
    foreach ([0, 2147483648, 1.5] as $timeoutMs) {
        checkInvalidArgument(fn () => $connection->publishBulkWithResult('publish-test', [$message], $timeoutMs));
    }
    checkInvalidArgument(fn () => $connection->publishBulkWithResult([], [$message], 50));
    echo 'RESULT=' . json_encode([
        $connection->publishBulkWithResult('publish-test', [], 50),
        $message->getMessageId(),
    ], JSON_THROW_ON_ERROR) . PHP_EOL;
    exit(0);
}
$withMetadata = in_array($mode, ['metadata-bulk', 'metadata-single'], true);
if ($mode === 'bulk' || $mode === 'single-benchmark' || $withMetadata) {
    $messages = [];
    for ($index = 0; $index < (int) $argv[3]; ++$index) {
        $body = sprintf(
            '{"interface":"OF001","sku":"P%06d","operation":"upsert","description":"%s"}',
            $index,
            str_repeat('x', 500 + $index % 4 * 450)
        );
        $item = new Azure\uAMQP\Message($body);
        if ($index % 2 === 0) {
            $item->setMessageId(sprintf('fixture-%04d', $index));
        }
        if ($withMetadata) {
            $item->setCorrelationId('correlation-' . $index);
            $item->setSubject('Product change ' . $index);
            $item->setContentType($index % 2 === 0 ? 'application/json' : 'application/x-of001');
            $item->setApplicationProperty('MessageType', 'S', 'Product-' . $index);
            $item->setApplicationProperty('Priority', 'I', -402 + $index);
            $item->setApplicationProperty('Version', 'L', 9000000000000 + $index);
            $item->setApplicationProperty('EffectiveAt', 'T', 1770000000123 + $index);
            $item->setApplicationProperty('Ratio', 'D', 1.25 + $index);
            $item->setApplicationProperty('Active', 'B', $index % 2 === 0);
        }
        $messages[] = $item;
    }
    $timeoutMs = (int) $argv[4];
    $start = hrtime(true);
    if ($mode === 'bulk' || $mode === 'metadata-bulk') {
        $result = $connection->publishBulkWithResult('publish-test', $messages, $timeoutMs);
    } else {
        $result = ['transport' => 'amqp', 'publishedCount' => 0, 'results' => []];
        foreach ($messages as $index => $item) {
            $single = $connection->publishWithResult('publish-test', $item, $timeoutMs);
            $single['inputIndex'] = $index;
            $result['publishedCount'] += $single['publishedCount'];
            $result['results'][] = $single;
        }
    }
    $elapsed = (hrtime(true) - $start) / 1000000;
    echo 'RESULT=' . json_encode([
        'result' => $result,
        'messageIds' => array_map(static fn ($item) => $item->getMessageId(), $messages),
        'elapsedMs' => $elapsed,
        'peakPhpBytes' => memory_get_peak_usage(),
        'maxRssKiB' => getrusage()['ru_maxrss'],
    ], JSON_THROW_ON_ERROR) . PHP_EOL;
    exit(0);
}
foreach ([null, new stdClass()] as $invalidMessage) {
    checkInvalidArgument(fn () => $connection->publishWithResult('publish-test', $invalidMessage), 'message must be');
    checkInvalidArgument(fn () => $connection->publish('publish-test', $invalidMessage), 'message must be');
}
foreach ([0, 2147483648] as $timeoutMs) {
    checkInvalidArgument(fn () => $connection->publishWithResult('publish-test', $message, $timeoutMs),
                         'timeoutMs must be between');
}
checkInvalidArgument(fn () => $connection->publishWithResult('publish-test', $message, 1.5), 'timeoutMs must be an integer');
checkInvalidArgument(fn () => $connection->publishWithResult([], $message), 'resourceName must be a string');
$attempts = [];
foreach ($mode === 'retry' ? [1000, 3000] : [1000] as $timeoutMs) {
    $start = hrtime(true);
    $result = $connection->publishWithResult('publish-test', $message, $timeoutMs);
    $attempts[] = [$result, $message->getMessageId(), (hrtime(true) - $start) / 1000000];
}
echo 'RESULT=' . json_encode($attempts, JSON_THROW_ON_ERROR) . PHP_EOL;
"""


def parse_result(php):
    output, _ = php.communicate(timeout=TEST_WAIT_SECONDS)
    assert php.returncode == 0, output
    result_line = next((line for line in output.splitlines() if line.startswith("RESULT=")), None)
    assert result_line, output
    return json.loads(result_line[7:])


def run(*outcomes, mode="result"):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(TEST_WAIT_SECONDS)
        port = str(listener.getsockname()[1])
        with subprocess.Popen(["php", "-r", PHP_CLIENT, port, mode], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True) as php:
            try:
                transfers = []
                for outcome in outcomes:
                    peer, _ = listener.accept()
                    with peer:
                        peer.settimeout(TEST_WAIT_SECONDS)
                        transfers.append(exchange(peer, outcome))
                return parse_result(php), transfers
            finally:
                if php.poll() is None:
                    php.kill()


def read_octets(encoded, offset, small, large):
    kind = encoded[offset]
    if kind == small:
        size = encoded[offset + 1]
        offset += 2
    else:
        assert kind == large, kind
        size = struct.unpack_from("!I", encoded, offset + 1)[0]
        offset += 5
    value = encoded[offset:offset + size]
    assert len(value) == size
    return value


def transfer_payload_start(transfer):
    return 5 + transfer[4] if transfer[3] == 0xC0 else 8 + struct.unpack_from("!I", transfer, 4)[0]


def expected_bulk_body(index):
    return json.dumps({
        "interface": "OF001",
        "sku": f"P{index:06d}",
        "operation": "upsert",
        "description": "x" * (500 + index % 4 * 450),
    }, separators=(",", ":")).encode("ascii")


def verify_bulk_transfer(transfer, index):
    payload_start = transfer_payload_start(transfer)
    properties = transfer.index(b"\x00\x53\x73", payload_start)
    message_id_offset = properties + {0xC0: 6, 0xD0: 12}[transfer[properties + 3]]
    message_id = read_octets(transfer, message_id_offset, 0xA1, 0xB1).decode("ascii")
    data_offset = transfer.index(b"\x00\x53\x75", properties) + 3
    body = read_octets(transfer, data_offset, 0xA0, 0xB0)
    expected_body = expected_bulk_body(index)
    assert body == expected_body, (index, len(body), len(expected_body))
    return message_id


def read_wire_value(data, offset):
    """Decode the fixture's AMQP value types, keeping their wire type tags."""
    kind = data[offset]
    offset += 1
    literals = {0x40: ("null", None), 0x41: ("boolean", True), 0x42: ("boolean", False),
                0x43: ("uint", 0), 0x45: ("list", [])}
    numbers = {0x50: ("ubyte", ">B"), 0x52: ("uint", ">B"), 0x54: ("int", ">b"),
               0x55: ("long", ">b"), 0x56: ("boolean", ">?"), 0x70: ("uint", ">I"),
               0x71: ("int", ">i"), 0x81: ("long", ">q"), 0x82: ("double", ">d"), 0x83: ("timestamp", ">q")}
    octets = {0xA0: "binary", 0xA1: "string", 0xA3: "symbol", 0xB0: "binary", 0xB1: "string", 0xB3: "symbol"}

    if kind in literals:
        return literals[kind], offset
    if kind in numbers:
        name, layout = numbers[kind]
        value = struct.unpack_from(layout, data, offset)[0]
        return (name, value), offset + struct.calcsize(layout)
    if kind in octets:
        width = 1 if kind < 0xB0 else 4
        size = int.from_bytes(data[offset:offset + width], "big")
        start = offset + width
        value = data[start:start + size]
        assert len(value) == size
        name = octets[kind]
        return (name, value if name == "binary" else value.decode("utf-8")), start + size

    assert kind in (0xC0, 0xC1, 0xD0, 0xD1), f"Unexpected AMQP type {kind:#x}"
    width = 1 if kind < 0xD0 else 4
    size = int.from_bytes(data[offset:offset + width], "big")
    end = offset + width + size
    count = int.from_bytes(data[offset + width:offset + 2 * width], "big")
    offset += 2 * width
    items = []
    for _ in range(count):
        item, offset = read_wire_value(data, offset)
        items.append(item)
    assert offset == end
    return ("map" if kind & 1 else "list", items), offset


def verify_metadata_transfer(transfer, index):
    offset = transfer_payload_start(transfer)
    sections = {}
    while offset < len(transfer):
        assert transfer[offset:offset + 2] == b"\x00\x53"
        descriptor = transfer[offset + 2]
        assert descriptor not in sections
        sections[descriptor], offset = read_wire_value(transfer, offset + 3)

    kind, properties = sections[0x73]
    assert kind == "list"
    assert properties[0][0] == "string"
    assert properties[3] == ("string", f"Product change {index}")
    assert properties[5] == ("string", f"correlation-{index}")
    assert properties[6] == ("symbol", "application/json" if index % 2 == 0 else "application/x-of001")

    kind, entries = sections[0x74]
    expected = {
        "MessageType": ("string", f"Product-{index}"),
        "Priority": ("int", -402 + index),
        "Version": ("long", 9000000000000 + index),
        "EffectiveAt": ("timestamp", 1770000000123 + index),
        "Ratio": ("double", 1.25 + index),
        "Active": ("boolean", index % 2 == 0),
    }
    assert kind == "map" and len(entries) == 2 * len(expected)
    assert dict(zip(entries[::2], entries[1::2])) == {("string", key): value for key, value in expected.items()}
    assert sections[0x75] == ("binary", expected_bulk_body(index))
    return properties[0][1]


def exchange_bulk(peer, outcomes, first_outcome_delay, verify_transfer):
    wire_ids = []
    with peer.makefile("rb") as reader:
        channel = open_sender(peer, reader, len(outcomes) + 1)
        for index, outcome in enumerate(outcomes):
            _, transfer = expect(reader, 0x14)  # TRANSFER
            wire_ids.append(verify_transfer(transfer, index))
            if outcome == "disconnect":
                return wire_ids
            if index == 0 and first_outcome_delay:
                time.sleep(first_outcome_delay)
            if outcome != "timeout":
                send_disposition(peer, channel, transfer, outcome)
        # A further TRANSFER is unexpected, including while a result is held back.
        wait_for_detach(reader)
    return wire_ids


def run_bulk(outcomes=(), count=None, timeout_ms=10000, mode="bulk", first_outcome_delay=0):
    wire_ids = []
    connection_count = 0
    single_send = mode in ("single-benchmark", "metadata-single")
    verify_transfer = verify_metadata_transfer if mode.startswith("metadata-") else verify_bulk_transfer
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(TEST_WAIT_SECONDS)
        port = str(listener.getsockname()[1])
        item_count = len(outcomes) if count is None else count
        with subprocess.Popen(
            ["php", "-r", PHP_CLIENT, port, mode, str(item_count), str(timeout_ms)],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        ) as php:
            try:
                cycles = len(outcomes) if single_send else (1 if outcomes else 0)
                for index in range(cycles):
                    peer, _ = listener.accept()
                    connection_count += 1
                    with peer:
                        peer.settimeout(TEST_WAIT_SECONDS)
                        peer.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                        if single_send:
                            wire = exchange(peer, outcomes[index])
                            wire_ids.append(verify_transfer(wire, index))
                        elif outcomes[0] == "opening-timeout":
                            exchange(peer, "opening-timeout")
                        else:
                            wire_ids.extend(exchange_bulk(peer, outcomes, first_outcome_delay, verify_transfer))
                result = parse_result(php)
                assert not select.select([listener], [], [], 0)[0], "Unexpected extra connection or retry"
                return result, wire_ids, connection_count
            finally:
                if php.poll() is None:
                    php.kill()


def verify(attempt, wire, outcome, disposition, count, code, condition):
    result, message_id, elapsed = attempt
    assert result["transport"] == "amqp", result
    assert result["messageId"] == message_id and message_id, result
    if wire:
        assert message_id.encode() in wire, result
    actual = (result["outcome"], result["disposition"], result["publishedCount"],
              result["errorCode"], result["errorCondition"])
    assert actual == (outcome, disposition, count, code, condition), result
    if code is None:
        assert result["errorMessage"] is None, result
    else:
        assert result["errorMessage"] and "synthetic peer detail" not in result["errorMessage"], result
    if code == "timeout":
        assert 750 <= elapsed < 3000, elapsed


def verify_bulk(report, wire_ids, expected_outcomes, expected_connections, connections):
    result = report["result"]
    items = result["results"]
    message_ids = report["messageIds"]
    assert result["transport"] == "amqp", result
    assert len(items) == len(expected_outcomes) == len(message_ids), result
    assert all(message_ids) and len(set(message_ids)) == len(message_ids), message_ids
    assert connections == expected_connections, connections
    assert wire_ids == message_ids[:len(wire_ids)], (wire_ids, message_ids)
    assert result["publishedCount"] == expected_outcomes.count("accepted"), result
    for index, (item, expected) in enumerate(zip(items, expected_outcomes)):
        assert item["transport"] == "amqp", item
        assert item["inputIndex"] == index and item["messageId"] == message_ids[index], item
        if index % 2 == 0:
            assert item["messageId"] == f"fixture-{index:04d}", item
        assert item["outcome"] == expected, item
        assert item["publishedCount"] == (1 if expected == "accepted" else 0), item
        if expected == "accepted":
            assert item["disposition"] == "accepted" and item["errorMessage"] is None, item
        else:
            assert item["errorMessage"] and "synthetic peer detail" not in item["errorMessage"], item
    return items


def verify_bulk_api():
    preflight, wire_ids, connections = run_bulk(mode="bulk-preflight")
    assert preflight == [{"transport": "amqp", "publishedCount": 0, "results": []}, None], preflight
    assert not wire_ids and connections == 0

    report, wire_ids, connections = run_bulk(("accept", "size", "release", "accept"))
    assert len(wire_ids) == 4, wire_ids
    items = verify_bulk(report, wire_ids, ["accepted", "not-accepted", "not-accepted", "accepted"], 1, connections)
    assert items[1]["disposition"] == "rejected", items[1]
    assert items[1]["errorCondition"] == "amqp:link:message-size-exceeded", items[1]

    for terminal, delay in (("disconnect", 0), ("timeout", 0.8)):
        report, wire_ids, connections = run_bulk(
            ("accept", terminal), count=4, timeout_ms=1500, first_outcome_delay=delay
        )
        assert len(wire_ids) == 2, wire_ids
        items = verify_bulk(report, wire_ids, ["accepted", "unknown", "failed", "failed"], 1, connections)
        assert all(item["errorCode"] == "not-submitted" for item in items[2:]), items[2:]
        if terminal == "timeout":
            assert items[1]["errorCode"] == "timeout", items[1]
            assert 1200 <= report["elapsedMs"] < 2050, report["elapsedMs"]

    report, wire_ids, connections = run_bulk(("opening-timeout",), count=3, timeout_ms=1000)
    assert not wire_ids, wire_ids
    items = verify_bulk(report, wire_ids, ["failed", "failed", "failed"], 1, connections)
    assert all(item["errorCode"] == "not-submitted" for item in items[1:]), items[1:]
    print("PHP bulk publish tests passed: argument preflight, partial rejections, unknown results and unsent items")

    for count, mode in ((50, "single-benchmark"), (50, "bulk"), (1000, "bulk")):
        report, wire_ids, connections = run_bulk(("accept",) * count, timeout_ms=60000, mode=mode)
        assert len(wire_ids) == count, wire_ids
        verify_bulk(report, wire_ids, ["accepted"] * count, count if mode == "single-benchmark" else 1, connections)
        print(
            f"{mode}: items={count}, accepted={report['result']['publishedCount']}, sender_attaches={connections}, "
            f"elapsed_ms={report['elapsedMs']:.1f}, php_peak_bytes={report['peakPhpBytes']}, "
            f"process_max_rss_kib={report['maxRssKiB']}"
        )


def verify_metadata_api():
    for mode, count in (("metadata-single", 1), ("metadata-bulk", 2)):
        report, wire_ids, connections = run_bulk(("accept",) * count, mode=mode)
        assert len(wire_ids) == count
        verify_bulk(report, wire_ids, ["accepted"] * count, 1, connections)
    print("PHP publish metadata tests passed: single and bulk wire types, values, message IDs and bodies")


def main():
    cases = [
        ("accept", "accepted", "accepted", 1, None, None),
        ("release", "not-accepted", None, 0, "not-accepted", None),
        ("opening-timeout", "failed", None, 0, "timeout", None),
        ("disconnect", "unknown", None, 0, "connection-closed", None),
    ]
    for peer_outcome, *expected in cases:
        attempts, transfers = run(peer_outcome)
        verify(attempts[0], transfers[0], *expected)

    for peer_outcome, condition in REJECTION_CONDITIONS.items():
        attempts, transfers = run(peer_outcome)
        verify(attempts[0], transfers[0], "not-accepted", "rejected", 0, "not-accepted", condition)

    attempts, transfers = run("sasl-reject", mode="auth")
    verify(attempts[0], transfers[0], "failed", None, 0, "connection-closed", None)

    attempts, transfers = run("timeout", "accept", mode="retry")
    verify(attempts[0], transfers[0], "unknown", None, 0, "timeout", None)
    verify(attempts[1], transfers[1], "accepted", "accepted", 1, None, None)
    assert attempts[0][1] == attempts[1][1], attempts

    legacy, _ = run("accept", mode="legacy")
    assert legacy == [None, None], legacy
    error, _ = run("reject", mode="legacy")
    assert isinstance(error, str) and "amqp:unauthorized-access" in error and "synthetic peer detail" not in error, error
    print("PHP publish result tests passed: acceptance, non-acceptance, timeouts, disconnect and explicit retry")
    verify_bulk_api()
    verify_metadata_api()


if __name__ == "__main__":
    main()
