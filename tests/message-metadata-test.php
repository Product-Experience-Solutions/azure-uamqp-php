<?php

declare(strict_types=1);

use Azure\uAMQP\Message;

function requireSame(mixed $expected, mixed $actual, string $description): void
{
    if ($expected !== $actual) {
        throw new RuntimeException($description . ': ' . var_export($actual, true));
    }
}

function requireRejected(callable $change, string $expectedError): void
{
    try {
        $change();
    } catch (Throwable $failure) {
        if (str_contains($failure->getMessage(), $expectedError)) {
            return;
        }
        throw $failure;
    }

    throw new RuntimeException('Invalid metadata was accepted: ' . $expectedError);
}

$message = new Message("body\0bytes");
requireSame("body\0bytes", $message->getBody(), 'Body bytes');
requireSame(null, $message->getMessageId(), 'Absent message ID');
requireSame(null, $message->getCorrelationId(), 'Absent correlation ID');
requireSame(null, $message->getContentType(), 'Absent content type');
requireSame(null, $message->getSubject(), 'Absent subject');
requireSame(0, $message->getDeliveryCount(), 'Initial delivery count');
requireSame([], $message->getApplicationProperties(), 'Absent application properties');
requireSame([], $message->getMessageAnnotations(), 'Absent message annotations');
requireSame(null, $message->getApplicationProperty('absent'), 'Absent property');
requireSame(null, $message->getMessageAnnotation('absent', 'T'), 'Absent annotation');
$message->setMessageId(str_repeat('é', 128));
requireSame(str_repeat('é', 128), $message->getMessageId(), '128-character UTF-8 message ID');
$message->setCorrelationId('synthetic-correlation');
$message->setContentType('application/json; charset=utf-8');
$message->setMessageId('metadata-test-id');
$message->setSubject('Propriétés OF001');
requireSame('metadata-test-id', $message->getMessageId(), 'Message ID');
requireSame('synthetic-correlation', $message->getCorrelationId(), 'Correlation ID');
requireSame('application/json; charset=utf-8', $message->getContentType(), 'MIME content type');
requireSame('Propriétés OF001', $message->getSubject(), 'UTF-8 subject');
$message->setApplicationProperty('name', 'S', 'synthetic');
$message->setApplicationProperty('number', 'I', 42);
$message->setApplicationProperty('active', 'B', true);
$message->setApplicationProperty('long', 'L', 9000000000000);
$message->setApplicationProperty('double', 'D', 1.25);
requireSame('synthetic', $message->getApplicationProperty('name'), 'String property');
requireSame(42, $message->getApplicationProperty('number', 'I'), 'Legacy integer getter');
requireSame('42', $message->getApplicationProperty('number', 'S'), 'Legacy string conversion');
requireSame(true, $message->getApplicationProperty('active'), 'Boolean property');
$message->setApplicationProperty('active', 'B', false);
requireSame(false, $message->getApplicationProperty('active'), 'False boolean property');
requireSame(9000000000000, $message->getApplicationProperty('long'), 'Long property');
requireSame(1.25, $message->getApplicationProperty('double'), 'Double property');
requireSame(5, count($message->getApplicationProperties()), 'Application property map');
$message->setApplicationProperty('number', 'I', 43);
requireSame(43, $message->getApplicationProperty('number'), 'Overwritten property');
$message->setMessageAnnotation('x-opt-scheduled-enqueue-time', 'T', 1770000000123);
requireSame(1770000000123, $message->getMessageAnnotation('x-opt-scheduled-enqueue-time'), 'Timestamp annotation');
requireSame(['x-opt-scheduled-enqueue-time' => 1770000000123], $message->getMessageAnnotations(), 'Annotations map');
$before = $message->getApplicationProperties();
requireRejected(fn () => $message->setApplicationProperty('', 'S', 'test'), 'nonempty');
requireRejected(fn () => $message->setApplicationProperty("bad\0key", 'S', 'test'), 'without null bytes');
requireRejected(fn () => $message->setApplicationProperty("bad\xffkey", 'S', 'test'), 'valid UTF-8');
requireRejected(fn () => $message->setApplicationProperty("\xed\xa0\x80", 'S', 'test'), 'valid UTF-8');
requireRejected(fn () => $message->setApplicationProperty('name', 'S', "\xf4\x90\x80\x80"), 'valid UTF-8');
requireRejected(fn () => $message->setApplicationProperty('number', 'I', 2147483648), '32-bit integer');
requireRejected(fn () => $message->setApplicationProperty('number', 'I', '7'), '32-bit integer');
requireRejected(fn () => $message->setApplicationProperty('active', 'B', 'true'), 'requires a boolean');
requireRejected(fn () => $message->setApplicationProperty('name', 'S', "bad\0value"), 'without null bytes');
requireRejected(fn () => $message->setApplicationProperty('name', 'S', str_repeat('x', 32768)), '32 KiB');
requireRejected(fn () => $message->setApplicationProperty('double', 'D', INF), 'finite number');
requireRejected(fn () => $message->setApplicationProperty('long', 'L', 1.5), '64-bit integer');
requireRejected(fn () => $message->setApplicationProperty('timestamp', 'T', 'now'), 'integer timestamp');
requireRejected(fn () => $message->setApplicationProperty('name', 'X', 'invalid'), 'Unsupported AMQP metadata type');
requireSame($before, $message->getApplicationProperties(), 'Rejected updates leave previous application properties intact');
requireRejected(fn () => $message->setMessageId(str_repeat('é', 129)), '1 to 128 characters');
requireRejected(fn () => $message->setSubject("bad\xff"), 'valid UTF-8');
requireRejected(fn () => $message->setSubject("\xf5\x80\x80\x80"), 'valid UTF-8');
requireRejected(fn () => $message->setCorrelationId("bad\0id"), 'without null bytes');
requireRejected(fn () => $message->setContentType('application/é'), 'printable ASCII');
requireSame('metadata-test-id', $message->getMessageId(), 'Rejected MessageId update is atomic');
requireSame('synthetic-correlation', $message->getCorrelationId(), 'Rejected CorrelationId update is atomic');
requireSame('application/json; charset=utf-8', $message->getContentType(), 'Rejected ContentType update is atomic');
requireSame('Propriétés OF001', $message->getSubject(), 'Rejected Subject update is atomic');
$copy = clone $message;
$message->setMessageId('changed-original-id');
$message->setCorrelationId('changed-correlation');
$message->setContentType('text/plain');
$message->setSubject('Changed subject');
$message->setApplicationProperty('number', 'I', 99);
$message->setMessageAnnotation('x-opt-scheduled-enqueue-time', 'T', 1770000000456);
unset($message);
requireSame('metadata-test-id', $copy->getMessageId(), 'Cloned message ID lifetime');
requireSame('synthetic-correlation', $copy->getCorrelationId(), 'Cloned correlation ID isolation');
requireSame('application/json; charset=utf-8', $copy->getContentType(), 'Cloned content type isolation');
requireSame('Propriétés OF001', $copy->getSubject(), 'Cloned subject isolation');
requireSame(43, $copy->getApplicationProperty('number'), 'Cloned property lifetime');
requireSame(1770000000123, $copy->getMessageAnnotation('x-opt-scheduled-enqueue-time'), 'Cloned annotation isolation');
requireSame("body\0bytes", $copy->getBody(), 'Cloned body lifetime');
unset($copy);
echo "PHP message metadata tests passed\n";
