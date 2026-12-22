"""Exercise the PHP publisher against an isolated peer with fixed AMQP outcomes."""

import json
import socket
import struct
import subprocess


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
        assert read_exact(reader, 8) == AMQP_HEADER
        if outcome == "opening-timeout":
            while True:
                try:
                    _, payload = read_frame(reader)
                except EOFError:
                    return b""
                assert payload[:3] != b"\x00\x53\x14", "Transfer sent before the peer opened the link"
        peer.sendall(AMQP_HEADER)
        expect(reader, 0x10)  # OPEN
        send(peer, 0, 0x10, text(b"publish-test-peer"))
        channel, _ = expect(reader, 0x11)  # BEGIN
        send(peer, channel, 0x11, b"\x60" + struct.pack("!H", channel), uint(0), uint(4096), uint(4096))
        expect(reader, 0x12)  # ATTACH
        send(peer, channel, 0x12, text(b"sender-link"), uint(0), TRUE, b"\x50\x00", b"\x50\x00",
             NULL, NULL, NULL, NULL, NULL, b"\x80" + struct.pack("!Q", 262144))
        send(peer, channel, 0x13, uint(0), uint(4096), uint(0), uint(4096), uint(0), uint(0), uint(1))
        _, transfer = expect(reader, 0x14)  # TRANSFER

        if outcome == "disconnect":
            return transfer
        if outcome != "timeout":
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
        try:
            expect(reader, 0x16)  # DETACH
        except EOFError:
            pass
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
function checkInvalidArgument(callable $call, string $reason): void {
    try {
        $call();
    } catch (Exception $error) {
        if (str_contains($error->getMessage(), $reason)) {
            return;
        }
        throw $error;
    }
    throw new LogicException('Invalid publish argument was accepted');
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
                output, _ = php.communicate(timeout=TEST_WAIT_SECONDS)
                assert php.returncode == 0, output
                result_line = next(line for line in output.splitlines() if line.startswith("RESULT="))
                return json.loads(result_line[7:]), transfers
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


if __name__ == "__main__":
    main()
