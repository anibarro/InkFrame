"""Quick Share receiver core against a simulated phone.

Builds tools/qs_host.c with main/qs_proto.c and main/pb.c, then plays the sending phone's side over TCP,
written from NearDrop's PROTOCOL.md with Python's `cryptography` (an independent implementation of the
key exchange, the key derivation, the PIN and the secure messages). Needs mbedTLS 4 built for the PC:
set MBEDTLS_DIR to its source and MBEDTLS_BUILD to its CMake build folder; skipped without them.
"""
from pathlib import Path
import hashlib
import hmac
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

from cryptography.hazmat.primitives import hashes, padding
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

ROOT = Path(__file__).resolve().parents[1]


# ---- protobuf, by hand ----

def varint(v):
    v &= (1 << 64) - 1
    out = bytearray()
    while True:
        b = v & 0x7f
        v >>= 7
        out.append(b | (0x80 if v else 0))
        if not v:
            return bytes(out)


def f_varint(n, v):
    return varint(n << 3) + varint(v)


def f_bytes(n, b):
    if isinstance(b, str):
        b = b.encode()
    return varint(n << 3 | 2) + varint(len(b)) + b


def parse(data):
    """Field number -> list of values (ints or bytes)."""
    fields, i = {}, 0
    while i < len(data):
        key, i = read_varint(data, i)
        number, wire = key >> 3, key & 7
        if wire == 0:
            value, i = read_varint(data, i)
        elif wire == 2:
            length, i = read_varint(data, i)
            value = data[i:i + length]
            i += length
        else:
            raise ValueError(f'wire type {wire}')
        fields.setdefault(number, []).append(value)
    return fields


def read_varint(data, i):
    v = shift = 0
    while True:
        b = data[i]
        i += 1
        v |= (b & 0x7f) << shift
        shift += 7
        if not b & 0x80:
            return v, i


def one(fields, n, default=None):
    return fields.get(n, [default])[-1]


def signed_bytes(n):
    """Java BigInteger.toByteArray."""
    length = (n.bit_length() + 8) // 8
    return n.to_bytes(length, 'big')


def hkdf(salt, ikm, info, length=32):
    return HKDF(hashes.SHA256(), length, salt, info).derive(ikm)


def pin(auth):
    h, m = 0, 1
    for b in auth:
        sb = b - 256 if b > 127 else b
        t = h + sb * m
        h = t % 9973 if t >= 0 else -(-t % 9973)  # C's remainder keeps the sign
        m = (m * 31) % 9973
    return f'{abs(h):04d}'


# ---- the phone ----

class Phone:
    def __init__(self, port):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=10)
        self.send_seq = 0
        self.recv_seq = 0
        self.keepalives_answered = 0

    def send_frame(self, data):
        self.sock.sendall(struct.pack('>I', len(data)) + data)

    def recv_frame(self):
        head = self.recv_exact(4)
        return self.recv_exact(struct.unpack('>I', head)[0])

    def recv_exact(self, n):
        out = b''
        while len(out) < n:
            chunk = self.sock.recv(n - len(out))
            if not chunk:
                raise EOFError('closed')
            out += chunk
        return out

    def handshake(self, name='Pixel of Edu'):
        info = bytes([1 << 1]) + os.urandom(16) + bytes([len(name.encode())]) + name.encode()
        request = f_varint(1, 1) + f_bytes(2, f_varint(1, 1) + f_bytes(2, f_bytes(1, 'AbCd') + f_bytes(6, info)))
        self.send_frame(request)

        self.key = ec.generate_private_key(ec.SECP256R1())
        nums = self.key.public_key().public_numbers()
        generic = f_varint(1, 1) + f_bytes(2, f_bytes(1, signed_bytes(nums.x)) + f_bytes(2, signed_bytes(nums.y)))
        finish = f_varint(1, 4) + f_bytes(2, f_bytes(1, generic))
        commitment = hashlib.sha512(finish).digest()
        init = f_varint(1, 1) + f_bytes(2, os.urandom(32)) + f_bytes(3, f_varint(1, 100) + f_bytes(2, commitment)) \
            + f_bytes(4, 'AES_256_CBC-HMAC_SHA256')
        client_init = f_varint(1, 2) + f_bytes(2, init)
        self.send_frame(client_init)

        server_init = self.recv_frame()
        m = parse(server_init)
        assert one(m, 1) == 3, 'expected SERVER_INIT'
        s = parse(one(m, 2))
        assert one(s, 1) == 1 and len(one(s, 2)) == 32 and one(s, 3) == 100
        gk = parse(one(s, 4))
        assert one(gk, 1) == 1
        point = parse(one(gk, 2))
        x, y = (int.from_bytes(one(point, i), 'big', signed=True) for i in (1, 2))
        assert x > 0 and y > 0
        server_pub = ec.EllipticCurvePublicNumbers(x, y, ec.SECP256R1()).public_key()
        self.send_frame(finish)

        shared = self.key.exchange(ec.ECDH(), server_pub)
        secret = hashlib.sha256(shared).digest()
        info = client_init + server_init
        auth = hkdf(b'UKEY2 v1 auth', secret, info)
        nxt = hkdf(b'UKEY2 v1 next', secret, info)
        d2d_salt = bytes.fromhex('82AA55A0D397F88346CA1CEE8D3909B95F13FA7DEB1D4AB38376B8256DA85510')
        client = hkdf(d2d_salt, nxt, b'client')
        server = hkdf(d2d_salt, nxt, b'server')
        sm = hashlib.sha256(b'SecureMessage').digest()
        self.enc_key, self.send_mac = hkdf(sm, client, b'ENC:2'), hkdf(sm, client, b'SIG:1')
        self.dec_key, self.recv_mac = hkdf(sm, server, b'ENC:2'), hkdf(sm, server, b'SIG:1')
        self.pin = pin(auth)

        response = f_varint(1, 1) + f_bytes(2, f_varint(1, 2) + f_bytes(3, f_varint(1, 0) + f_varint(3, 1)
                                                                      + f_bytes(4, f_varint(1, 1))))
        self.send_frame(response)
        theirs = parse(parse(self.recv_frame())[2][0])
        assert one(theirs, 1) == 2 and one(parse(one(theirs, 3)), 3) == 1, 'expected an accepting connection response'

    # secure messages
    def send_offline(self, v1, tamper=False):
        self.send_seq += 1
        d2d = f_bytes(1, f_varint(1, 1) + f_bytes(2, v1)) + f_varint(2, self.send_seq)
        iv = os.urandom(16)
        padder = padding.PKCS7(128).padder()
        plain = padder.update(d2d) + padder.finalize()
        enc = Cipher(algorithms.AES(self.enc_key), modes.CBC(iv)).encryptor()
        body = enc.update(plain) + enc.finalize()
        header = f_varint(1, 1) + f_varint(2, 2) + f_bytes(5, iv) + f_bytes(6, f_varint(1, 13) + f_varint(2, 1))
        hb = f_bytes(1, header) + f_bytes(2, body)
        sig = hmac.new(self.send_mac, hb, 'sha256').digest()
        if tamper:
            sig = bytes([sig[0] ^ 1]) + sig[1:]
        self.send_frame(f_bytes(1, hb) + f_bytes(2, sig))

    def recv_offline(self):
        """The next offline V1 frame that is not a keep-alive (those are answered)."""
        while True:
            m = parse(self.recv_frame())
            hb, sig = one(m, 1), one(m, 2)
            assert hmac.compare_digest(hmac.new(self.recv_mac, hb, 'sha256').digest(), sig), 'bad server signature'
            hbf = parse(hb)
            header = parse(one(hbf, 1))
            assert one(header, 1) == 1 and one(header, 2) == 2
            meta = parse(one(header, 6))
            assert one(meta, 1) == 13 and one(meta, 2) == 1
            dec = Cipher(algorithms.AES(self.dec_key), modes.CBC(one(header, 5))).decryptor()
            padded = dec.update(one(hbf, 2)) + dec.finalize()
            unpad = padding.PKCS7(128).unpadder()
            d2d = parse(unpad.update(padded) + unpad.finalize())
            self.recv_seq += 1
            assert one(d2d, 2) == self.recv_seq, 'server sequence number'
            frame = parse(one(d2d, 1))
            v1 = parse(one(frame, 2))
            if one(v1, 1) == 5:  # keep-alive
                if not one(parse(one(v1, 6, b'')), 1, 0):
                    self.send_offline(f_varint(1, 5) + f_bytes(6, f_varint(1, 1)))
                    self.keepalives_answered += 1
                continue
            return v1

    def recv_sharing(self):
        """A sharing frame sent as a bytes payload (a full chunk, then an empty last one)."""
        data = b''
        while True:
            v1 = self.recv_offline()
            assert one(v1, 1) == 3, f'expected a payload transfer, got {one(v1, 1)}'
            pt = parse(one(v1, 4))
            header, chunk = parse(one(pt, 2)), parse(one(pt, 3))
            assert one(header, 2) == 1
            assert one(chunk, 2, 0) == len(data)
            data += one(chunk, 3, b'')
            if one(chunk, 1, 0) & 1:
                assert one(header, 3) == len(data)
                return parse(one(parse(data), 2))

    def send_payload(self, pid, ptype, total, offset, body, last):
        chunk = f_varint(1, 1 if last else 0) + f_varint(2, offset) + (f_bytes(3, body) if body else b'')
        header = f_varint(1, pid) + f_varint(2, ptype) + f_varint(3, total)
        pt = f_varint(1, 1) + f_bytes(2, header) + f_bytes(3, chunk)
        self.send_offline(f_varint(1, 3) + f_bytes(4, pt))

    def send_sharing(self, v1frame):
        data = f_varint(1, 1) + f_bytes(2, v1frame)
        pid = int.from_bytes(os.urandom(7), 'big')
        self.send_payload(pid, 1, len(data), 0, data, False)
        self.send_payload(pid, 1, len(data), len(data), b'', True)

    def pair(self):
        f = self.recv_sharing()
        assert one(f, 1) == 3 and len(one(parse(one(f, 4)), 1)) == 72
        self.send_sharing(f_varint(1, 3) + f_bytes(4, f_bytes(1, os.urandom(72)) + f_bytes(2, os.urandom(6))))
        f = self.recv_sharing()
        assert one(f, 1) == 4 and one(parse(one(f, 5)), 1) == 3
        self.send_sharing(f_varint(1, 4) + f_bytes(5, f_varint(1, 3)))

    def introduce(self, files):
        intro = b''.join(f_bytes(1, f_bytes(1, name) + f_varint(2, 1) + f_varint(3, pid) + f_varint(4, len(data))
                                 + f_bytes(5, mime)) for name, mime, pid, data in files)
        self.send_sharing(f_varint(1, 1) + f_bytes(2, intro))
        f = self.recv_sharing()
        assert one(f, 1) == 2
        return one(parse(one(f, 3)), 1)


def build_unit(work):
    src, bld = os.environ['MBEDTLS_DIR'], os.environ['MBEDTLS_BUILD']
    exe = work / 'qs_unit'
    subprocess.run(['cc', '-std=c11', '-D_DEFAULT_SOURCE', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                    f'-I{ROOT / "main"}', f'-I{src}/tf-psa-crypto/include', f'-I{src}/tf-psa-crypto/drivers/builtin/include',
                    f'-I{src}/include', f'-I{bld}/tf-psa-crypto/include', str(ROOT / 'tools/qs_unit.c'),
                    str(ROOT / 'main/qs_proto.c'), str(ROOT / 'main/qs_mdns.c'), str(ROOT / 'main/pb.c'),
                    str(Path(bld) / 'library/libtfpsacrypto.a'), '-o', str(exe)], check=True)
    return exe


def test_unit_and_mdns(work):
    """wifi.txt, card names, advertising names, and the mDNS packets read back with dnspython."""
    import base64
    import dns.message
    import dns.rdatatype
    exe = build_unit(work)
    service = '_FC9F5ED42C8A._tcp.local.'
    instance_q = base64.urlsafe_b64encode(b'\x23AbCd\xfc\x9f\x5e\x00\x00').decode().rstrip('=')
    queries = [dns.message.make_query(service, 'PTR'), dns.message.make_query('_services._dns-sd._udp.local.', 'PTR'),
               dns.message.make_query(f'{instance_q}.{service}', 'SRV'), dns.message.make_query('inkframe-abcd.local.', 'A'),
               dns.message.make_query('_googlecast._tcp.local.', 'PTR')]
    for q in queries:
        q.id = 0
    stdin = ''.join(q.to_wire().hex() + '\n' for q in queries)
    out = subprocess.run([str(exe)], input=stdin, capture_output=True, text=True, check=True).stdout.splitlines()
    lines = [line.split(' ', 1) for line in out]
    values = {}
    for key, value in lines:
        values.setdefault(key, []).append(value)
    assert values['service'] == [instance_q], (values['service'], instance_q)
    info = base64.urlsafe_b64decode(values['txt'][0] + '=' * (-len(values['txt'][0]) % 4))
    assert info[0] == 3 << 1 and info[1:17] == bytes(range(1, 17)) and info[17] == 8 and info[18:] == b'InkFrame'

    def records(hexstr):
        m = dns.message.from_wire(bytes.fromhex(hexstr))
        return {(str(r.name), dns.rdatatype.to_text(r.rdtype)): (r.ttl, [x.to_text() for x in r]) for r in m.answer}

    full = f'{instance_q}.{service}'
    ann = records(values['announce'][0])
    assert ann[(service, 'PTR')] == (120, [full]), ann
    # The unique records carry the mDNS cache-flush bit in their class, so dnspython shows them as raw data.
    host_wire = b'\x0dinkframe-abcd\x05local\x00'
    assert ann[(full, 'SRV')] == (120, [f'\\# {6 + len(host_wire)} 00000000a112{host_wire.hex()}']), ann
    assert ann[(full, 'TXT')] == (120, [f'"n={values["txt"][0]}"']), ann
    assert ann[('inkframe-abcd.local.', 'A')] == (120, ['\\# 4 c0a8014d']), ann
    assert all(ttl == 0 for ttl, _ in records(values['goodbye'][0]).values())
    answers = [records(a) if a else {} for a in values['answer']]
    assert set(answers[0]) == set(ann), answers[0]
    assert answers[1] == {('_services._dns-sd._udp.local.', 'PTR'): (120, [service])}, answers[1]
    assert set(answers[2]) == {(full, 'SRV'), (full, 'TXT'), ('inkframe-abcd.local.', 'A')}, answers[2]
    assert set(answers[3]) == {('inkframe-abcd.local.', 'A')}, answers[3]
    assert values['answer'][4] == '', 'answered a question about another service'
    print('unit + mdns: ok')


def build(work):
    src, bld = os.environ.get('MBEDTLS_DIR'), os.environ.get('MBEDTLS_BUILD')
    if not src or not bld:
        print('test_quickshare: skipped (set MBEDTLS_DIR and MBEDTLS_BUILD to an mbedTLS 4 source and build)')
        sys.exit(0)
    exe = work / 'qs_host'
    libs = [Path(bld) / 'library/libtfpsacrypto.a']
    cmd = ['cc', '-std=c11', '-D_DEFAULT_SOURCE', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g', '-O1',
           f'-I{ROOT / "main"}', f'-I{src}/tf-psa-crypto/include', f'-I{src}/tf-psa-crypto/drivers/builtin/include',
           f'-I{src}/include', f'-I{bld}/tf-psa-crypto/include', str(ROOT / 'tools/qs_host.c'), str(ROOT / 'main/qs_proto.c'),
           str(ROOT / 'main/pb.c'), *map(str, libs), '-o', str(exe)]
    subprocess.run(cmd, check=True)
    return exe


def start(exe, work, name):
    folder = work / name
    folder.mkdir()
    port_file = work / f'{name}.port'
    proc = subprocess.Popen([str(exe), str(folder), str(port_file)], stdout=subprocess.PIPE, text=True,
                            env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1'})
    for _ in range(100):
        if port_file.exists() and port_file.read_text().strip():
            return proc, folder, int(port_file.read_text())
        time.sleep(0.05)
    raise RuntimeError('receiver did not start')


def finish(proc):
    out, _ = proc.communicate(timeout=30)
    assert proc.returncode == 0, f'receiver exited {proc.returncode}:\n{out}'
    return out


def test_receive(exe, work):
    proc, folder, port = start(exe, work, 'receive')
    phone = Phone(port)
    phone.handshake()
    phone.pair()
    photo = os.urandom(700_000)
    png = os.urandom(3000)
    skipped = os.urandom(5000)
    files = [('IMG_20261213_101500.jpg', 'image/jpeg', 11, photo), ('Screenshot.png', 'image/png', 22, png),
             ('notes.pdf', 'application/pdf', 33, skipped), ('../evil:name', 'image/jpeg', 44, b'\xff\xd8\xff')]
    assert phone.introduce(files) == 1, 'expected ACCEPT'
    # Chunks as Android sends them: up to 512 KB each, then an empty last chunk. A keep-alive in between.
    for name, mime, pid, data in files:
        for offset in range(0, len(data), 512 * 1024):
            phone.send_payload(pid, 2, len(data), offset, data[offset:offset + 512 * 1024], False)
        phone.send_payload(pid, 2, len(data), len(data), b'', True)
        if pid == 11:
            phone.send_offline(f_varint(1, 5) + f_bytes(6, f_varint(1, 0)))
    # The server answers our keep-alive with an ack, then says goodbye once everything arrived.
    seen_ack = False
    while True:
        m = parse(phone.recv_frame())
        hb = one(m, 1)
        hbf = parse(hb)
        header = parse(one(hbf, 1))
        dec = Cipher(algorithms.AES(phone.dec_key), modes.CBC(one(header, 5))).decryptor()
        padded = dec.update(one(hbf, 2)) + dec.finalize()
        unpad = padding.PKCS7(128).unpadder()
        d2d = parse(unpad.update(padded) + unpad.finalize())
        v1 = parse(one(parse(one(d2d, 1)), 2))
        if one(v1, 1) == 5:
            seen_ack |= bool(one(parse(one(v1, 6, b'')), 1, 0))
            continue
        assert one(v1, 1) == 6, f'expected a disconnection, got {one(v1, 1)}'
        break
    assert seen_ack, 'keep-alive was not acknowledged'
    out = finish(proc)
    assert f'pin={phone.pin}' in out, f'PIN mismatch: phone {phone.pin}\n{out}'
    assert 'peer=Pixel of Edu' in out
    assert (folder / 'IMG_20261213_101500.jpg').read_bytes() == photo
    assert (folder / 'Screenshot.png').read_bytes() == png
    assert (folder / 'evil_name.jpg').read_bytes() == b'\xff\xd8\xff', sorted(os.listdir(folder))
    assert not (folder / 'notes.pdf').exists()
    assert f'FINAL 8 error=- bytes={len(photo) + len(png) + 3}/{len(photo) + len(png) + 3}' in out, out
    print(f'receive: ok (PIN {phone.pin}, {len(photo) + len(png) + 3} bytes kept)')


def test_reject(exe, work):
    proc, folder, port = start(exe, work, 'reject')
    phone = Phone(port)
    phone.handshake()
    phone.pair()
    assert phone.introduce([('doc.pdf', 'application/pdf', 5, b'x' * 10)]) == 4, 'expected UNSUPPORTED'
    out = finish(proc)
    assert 'FINAL 9 error=NO JPG OR PNG' in out, out
    assert not os.listdir(folder)
    print('reject: ok')


def test_tamper(exe, work):
    proc, folder, port = start(exe, work, 'tamper')
    phone = Phone(port)
    phone.handshake()
    phone.recv_sharing()
    phone.send_offline(f_varint(1, 5) + f_bytes(6, f_varint(1, 0)), tamper=True)
    out = finish(proc)
    assert 'FINAL 10 error=BAD SIGNATURE' in out, out
    print('tamper: ok')


def test_cancel_midway(exe, work):
    proc, folder, port = start(exe, work, 'cancel')
    phone = Phone(port)
    phone.handshake()
    phone.pair()
    data = os.urandom(100_000)
    assert phone.introduce([('a.jpg', 'image/jpeg', 7, data)]) == 1
    phone.send_payload(7, 2, len(data), 0, data[:40_000], False)
    phone.sock.close()
    out = finish(proc)
    assert 'END a.jpg partial' in out and 'FINAL 10' in out, out
    print('cancel: ok')


def main():
    with tempfile.TemporaryDirectory(prefix='qs-test-') as d:
        work = Path(d)
        exe = build(work)
        test_unit_and_mdns(work)
        test_receive(exe, work)
        test_reject(exe, work)
        test_tamper(exe, work)
        test_cancel_midway(exe, work)


if __name__ == '__main__':
    main()
