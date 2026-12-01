#!/usr/bin/env python3
"""Independent TLS (Python/OpenSSL) and MQTT wire peer; loopback only.

OpenSSL is a test oracle and certificate generator, never a runtime dependency
of the C protocol core or probe. No production gateway configuration is used.
"""
import argparse
import base64
import hashlib
import json
import pathlib
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time


def command(*args):
    return subprocess.run([str(a) for a in args], check=True, capture_output=True, timeout=30)


def create_ca(root, name):
    key, pem = root / (name + '.key'), root / (name + '.pem')
    config = root / (name + '.conf')
    config.write_text('[req]\nprompt=no\ndistinguished_name=dn\nx509_extensions=ca_ext\n'
                      '[dn]\nCN=' + name + '\n[ca_ext]\n'
                      'subjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid:always\n'
                      'basicConstraints=critical,CA:TRUE,pathlen:1\n'
                      'keyUsage=critical,keyCertSign,cRLSign\n', encoding='ascii')
    command('openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', key,
            '-out', pem, '-subj', '/CN=' + name, '-days', '2', '-sha256', '-config', config)
    return pem, key


def issue(root, name, issuer, issuer_key, san='DNS:localhost,IP:127.0.0.1',
          ca=False, extra='', days=2):
    key, csr, pem, extensions = (root / (name + suffix) for suffix in ('.key', '.csr', '.pem', '.ext'))
    command('openssl', 'req', '-new', '-newkey', 'rsa:2048', '-nodes', '-keyout', key,
            '-out', csr, '-subj', '/CN=' + name)
    text = ('basicConstraints=critical,CA:TRUE,pathlen:0\n'
            'keyUsage=critical,keyCertSign,cRLSign\n') if ca else (
                'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n'
                'extendedKeyUsage=serverAuth\nsubjectAltName=' + san + '\n')
    extensions.write_text(text + extra, encoding='ascii')
    command('openssl', 'x509', '-req', '-in', csr, '-CA', issuer, '-CAkey', issuer_key,
            '-CAcreateserial', '-out', pem, '-days', str(days), '-sha256', '-extfile', extensions)
    return pem, key


def packet(header, body=b''):
    remaining, length = len(body), bytearray()
    while True:
        byte = remaining % 128
        remaining //= 128
        length.append(byte | (128 if remaining else 0))
        if not remaining:
            break
    return bytes([header]) + length + body


def mqtt_string(value):
    return struct.pack('!H', len(value)) + value


def exact(stream, length):
    data = bytearray()
    while len(data) < length:
        piece = stream.recv(length - len(data))
        if not piece:
            raise EOFError('peer closed')
        data.extend(piece)
    return bytes(data)


def read_packet(stream):
    header, length, multiplier = exact(stream, 1)[0], 0, 1
    for _ in range(4):
        byte = exact(stream, 1)[0]
        length += (byte & 127) * multiplier
        if not byte & 128:
            if length > 16384:
                raise ValueError('test peer packet limit')
            return header, exact(stream, length)
        multiplier *= 128
    raise ValueError('invalid remaining length')


def string_at(data, offset):
    if offset + 2 > len(data):
        raise ValueError('truncated string')
    length = struct.unpack_from('!H', data, offset)[0]
    start = offset + 2
    if start + length > len(data):
        raise ValueError('truncated string bytes')
    return data[start:start + length], start + length


class Peer:
    def __init__(self, cert, key, refuse=False):
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.minimum_version = self.context.maximum_version = ssl.TLSVersion.TLSv1_2
        self.context.set_ciphers('ECDHE-RSA-AES128-GCM-SHA256')
        self.context.set_ecdh_curve('prime256v1')
        self.context.load_cert_chain(str(cert), str(key))
        self.listener = socket.socket()
        self.listener.bind(('127.0.0.1', 0))
        self.listener.listen(1)
        self.listener.settimeout(10)
        self.port = self.listener.getsockname()[1]
        self.refuse = refuse
        self.result = {'connect': 0, 'publish': 0, 'subscribe': 0, 'puback': 0, 'ping': 0}
        self.error = None
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        raw = stream = None
        try:
            raw, _ = self.listener.accept()
            raw.settimeout(10)
            stream = self.context.wrap_socket(raw, server_side=True)
            header, body = read_packet(stream)
            assert header == 0x10
            protocol, offset = string_at(body, 0)
            assert protocol == b'MQTT' and body[offset] == 4
            flags = body[offset + 1]
            assert flags & 2 and not flags & 1
            client_id, offset = string_at(body, offset + 4)
            assert client_id
            if flags & 4:
                _, offset = string_at(body, offset)
                _, offset = string_at(body, offset)
            if flags & 128:
                username, offset = string_at(body, offset)
                assert username == b'fixture-user'
            if flags & 64:
                password, offset = string_at(body, offset)
                assert password == b'fixture-password'
            assert offset == len(body)
            self.result['connect'] += 1
            self.result['cipher'] = stream.cipher()[0]
            stream.sendall(packet(0x20, bytes([0, 5 if self.refuse else 0])))
            if self.refuse:
                return
            header, body = read_packet(stream)
            assert header == 0x82 and len(body) >= 5
            sub_id = body[:2]
            topic, offset = string_at(body, 2)
            assert offset + 1 == len(body) and body[offset] == 1
            self.result['subscribe'] += 1
            stream.sendall(packet(0x90, sub_id + b'\x01'))
            header, body = read_packet(stream)
            assert header == 0x32
            publish_topic, offset = string_at(body, 0)
            assert publish_topic == topic
            publish_id = body[offset:offset + 2]
            payload = body[offset + 2:]
            self.result['publish'] += 1
            self.result['payload_sha256'] = hashlib.sha256(payload).hexdigest()
            stream.sendall(packet(0x40, publish_id))
            stream.sendall(packet(0x32, mqtt_string(topic) + b'\x43\x21' + payload))
            while True:
                header, body = read_packet(stream)
                if header == 0x40:
                    assert body == b'\x43\x21'
                    self.result['puback'] += 1
                elif header == 0xc0:
                    assert not body
                    self.result['ping'] += 1
                    stream.sendall(packet(0xd0))
                elif header == 0xe0:
                    assert not body
                    break
                else:
                    raise AssertionError(('unexpected MQTT packet', header))
            stream.settimeout(5)
            plain = stream.unwrap()
            self.result['close_notify'] = True
            plain.close()
            stream = None
        except (OSError, ValueError, AssertionError, EOFError) as error:
            self.error = repr(error)
        finally:
            if stream is not None:
                stream.close()
            elif raw is not None:
                raw.close()
            self.listener.close()

    def join(self):
        self.thread.join(12)
        assert not self.thread.is_alive(), 'TLS reference peer leaked a thread'


class Relay:
    """TLS record-aware byte relay; never decrypts or supplies TLS algorithms."""
    def __init__(self, backend, mode='', fragment=0):
        self.backend, self.mode, self.fragment = backend, mode, fragment
        self.listener = socket.socket()
        self.listener.bind(('127.0.0.1', 0))
        self.listener.listen(1)
        self.listener.settimeout(10)
        self.port = self.listener.getsockname()[1]
        self.changed = False
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def copy(self, source, destination, from_server):
        seen_ccs = False
        try:
            while True:
                header = exact(source, 5)
                body = exact(source, int.from_bytes(header[3:5], 'big'))
                wire = bytearray(header + body)
                if from_server and not self.changed:
                    if self.mode == 'bad-record-length':
                        wire[3:5] = b'\xff\xff'
                        self.changed = True
                    elif self.mode == 'bad-finished' and seen_ccs and header[0] == 22:
                        wire[-1] ^= 1
                        self.changed = True
                    elif self.mode == 'bad-application' and seen_ccs and header[0] == 23:
                        wire[-1] ^= 1
                        self.changed = True
                    elif self.mode == 'bad-server-key' and not seen_ccs and header[0] == 22:
                        offset = 5
                        while offset + 4 <= len(wire):
                            size = int.from_bytes(wire[offset + 1:offset + 4], 'big')
                            if offset + 4 + size > len(wire):
                                break
                            if wire[offset] == 12:
                                wire[offset + 3 + size] ^= 1
                                self.changed = True
                                break
                            offset += 4 + size
                if header[0] == 20:
                    seen_ccs = True
                n = self.fragment or len(wire)
                for start in range(0, len(wire), n):
                    destination.sendall(wire[start:start + n])
        except (OSError, EOFError):
            try:
                destination.shutdown(socket.SHUT_WR)
            except OSError:
                pass

    def run(self):
        client = server = None
        try:
            client, _ = self.listener.accept()
            server = socket.create_connection(('127.0.0.1', self.backend), timeout=10)
            client.settimeout(10)
            server.settimeout(10)
            client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            server.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            upstream = threading.Thread(target=self.copy, args=(client, server, False), daemon=True)
            upstream.start()
            self.copy(server, client, True)
            upstream.join(12)
            assert not upstream.is_alive(), 'TLS relay leaked a thread'
        finally:
            if client:
                client.close()
            if server:
                server.close()
            self.listener.close()

    def join(self):
        self.thread.join(14)
        assert not self.thread.is_alive(), 'TLS relay leaked its owner thread'


def tamper_certificate(source, destination):
    data = bytearray(ssl.PEM_cert_to_DER_cert(source.read_text(encoding='ascii')))
    data[-1] ^= 1
    encoded = base64.b64encode(data).decode('ascii')
    destination.write_text('-----BEGIN CERTIFICATE-----\n' +
                           '\n'.join(encoded[i:i + 64] for i in range(0, len(encoded), 64)) +
                           '\n-----END CERTIFICATE-----\n', encoding='ascii')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--probe', type=pathlib.Path,
                        default=pathlib.Path(__file__).resolve().parents[1] / 'tools/protocol_probe')
    parser.add_argument('--json', type=pathlib.Path)
    parser.add_argument('--quick', action='store_true')
    args = parser.parse_args()
    results = []
    with tempfile.TemporaryDirectory(prefix='pure-c-mqtt-') as temporary:
        root = pathlib.Path(temporary)
        ca, ca_key = create_ca(root, 'ProtocolRoot')
        leaf, key = issue(root, 'localhost', ca, ca_key)
        x509_test = args.probe.parent.parent / 'tests/test_proto_x509'
        if x509_test.exists():
            validation = command(x509_test, leaf, ca)
            print(validation.stdout.decode('utf-8').strip(), flush=True)
        other_ca, _ = create_ca(root, 'OtherRoot')
        payload_file, password_file = root / 'payload.bin', root / 'password.bin'
        password_file.write_bytes(b'fixture-password')
        payload_file.write_bytes(bytes(range(256)) * 40 + b'\x00\xff-end')

        def case(name, cert=leaf, private=key, trust=ca, identity='localhost', mode='',
                 fragment=0, write_chunk=16384, binary=False, idle=0, expected=True,
                 before_mqtt=True, refuse=False):
            peer = Peer(cert, private, refuse=refuse)
            relay = Relay(peer.port, mode=mode, fragment=fragment) if mode or fragment else None
            port = relay.port if relay else peer.port
            command_line = [str(args.probe), '--host', '127.0.0.1', '--port', str(port),
                            '--server-name', identity, '--ca', str(trust), '--topic', 'fixture/pure-c',
                            '--write-chunk', str(write_chunk), '--idle', str(idle), '--timeout', '15',
                            '--username', 'fixture-user', '--password-file', str(password_file)]
            if binary:
                command_line += ['--payload-file', str(payload_file)]
            process = subprocess.run(command_line, capture_output=True, text=True, timeout=20)
            peer.join()
            if relay:
                relay.join()
                if mode:
                    assert relay.changed, (name, 'relay did not modify a record')
            lines = [line for line in process.stdout.splitlines() if line.startswith('{')]
            assert lines, (name, process.returncode, process.stdout, process.stderr)
            result = json.loads(lines[-1])
            if expected:
                assert process.returncode == 0, (name, result, process.stderr, peer.error)
                assert all(result[k] for k in ('tls_authenticated', 'mqtt_connected', 'subscribed', 'puback', 'received'))
                assert peer.result['connect'] == peer.result['publish'] == peer.result['subscribe'] == peer.result['puback'] == 1
                assert peer.result.get('close_notify'), (name, peer.error)
                expected_payload = payload_file.read_bytes() if binary else b'pure-c-secure-probe'
                assert peer.result['payload_sha256'] == hashlib.sha256(expected_payload).hexdigest()
                if idle:
                    assert peer.result['ping'] >= 1
            else:
                assert process.returncode != 0, (name, result)
                assert not result['received']
                if before_mqtt:
                    assert peer.result['connect'] == 0 and result['application_bytes'] == 0, (name, result, peer.result)
            assert 'fixture-password' not in process.stdout + process.stderr
            entry = {'case': name, 'passed': True, 'probe': result, 'peer': peer.result,
                     'rejection': process.stderr.strip() if not expected else ''}
            results.append(entry)
            print(json.dumps({'case': name, 'passed': True, 'status': process.returncode}), flush=True)

        case('secure-publish-subscribe-qos1')
        case('ipv4-certificate-identity', identity='127.0.0.1')
        case('untrusted-CA', trust=other_ca, expected=False)
        case('wrong-service-identity', identity='wrong.example.test', expected=False)
        if not args.quick:
            intermediate, intermediate_key = issue(root, 'Intermediate', ca, ca_key, ca=True)
            child, child_key = issue(root, 'child', intermediate, intermediate_key)
            chain_file = root / 'chain.pem'
            chain_file.write_bytes(child.read_bytes() + intermediate.read_bytes())
            case('intermediate-chain', cert=chain_file, private=child_key)
            wildcard, wildcard_key = issue(root, 'wildcard', ca, ca_key, san='DNS:*.example.test')
            case('wildcard-single-label', cert=wildcard, private=wildcard_key, identity='device.example.test')
            case('wildcard-multiple-labels-rejected', cert=wildcard, private=wildcard_key,
                 identity='nested.device.example.test', expected=False)
            critical, critical_key = issue(root, 'critical', ca, ca_key, extra='1.2.3.4=critical,DER:05:00\n')
            case('unsupported-critical-extension', cert=critical, private=critical_key, expected=False)
            expired, expired_key = issue(root, 'expired', ca, ca_key, days=-1)
            case('expired-certificate', cert=expired, private=expired_key, expected=False)
            broken = root / 'bad-signature.pem'
            tamper_certificate(leaf, broken)
            case('certificate-signature-tampered', cert=broken, expected=False)
            case('one-byte-transport-fragments', fragment=1, write_chunk=1)
            case('binary-payload-multiple-records', binary=True, fragment=13, write_chunk=17)
            case('keep-alive-ping', idle=3)
            case('server-key-signature-tampered', mode='bad-server-key', expected=False)
            case('finished-authentication-tag-tampered', mode='bad-finished', expected=False)
            case('application-authentication-tag-tampered', mode='bad-application', expected=False, before_mqtt=False)
            case('oversized-TLS-record-rejected', mode='bad-record-length', expected=False)
            case('MQTT-authentication-refused', refuse=True, expected=False, before_mqtt=False)
        summary = {'status': 'passed', 'cases': len(results), 'results': results}
        if args.json:
            args.json.parent.mkdir(parents=True, exist_ok=True)
            args.json.write_text(json.dumps(summary, indent=2) + '\n', encoding='utf-8')
        print(json.dumps({'status': 'passed', 'cases': len(results)}))


if __name__ == '__main__':
    main()
