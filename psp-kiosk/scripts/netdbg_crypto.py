"""RFS1 authenticated encrypted session client for RoboFramePSP netdbg.

Matches psp-kiosk/netdbg_sec.c byte-for-byte:
  - Ephemeral X25519 key exchange (forward secrecy)
  - 256-bit PSK mixed into HKDF-SHA256 (mutual auth)
  - ChaCha20-Poly1305 AEAD frames with monotonic 64-bit sequence counters
"""
import hmac
import hashlib
import os
import socket
import struct

from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives import hashes, serialization

RFS_MAGIC = b"RFS1"
RFS_INFO = b"roboframe-netdbg-v1"
MAX_FRAME = 4096
TAG_LEN = 16
DEFAULT_KEY_PATH = os.path.expanduser("~/.config/roboframe/netdbg.key")


def load_psk(key_arg=None):
    """Resolve 32-byte PSK from --key, $NETDBG_KEY, or ~/.config/roboframe/netdbg.key."""
    raw = key_arg or os.environ.get("NETDBG_KEY", "").strip()
    if not raw and os.path.isfile(DEFAULT_KEY_PATH):
        with open(DEFAULT_KEY_PATH, "r") as f:
            raw = f.read().strip()
    if not raw:
        return None
    if len(raw) != 64:
        raise ValueError("netdbg key must be exactly 64 hex characters (256-bit)")
    return bytes.fromhex(raw)


def _recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError(f"connection closed ({len(buf)}/{n} bytes)")
        buf.extend(chunk)
    return bytes(buf)


class NetDbgClient:
    """Wraps a connected TCP socket with optional RFS1 encryption."""

    def __init__(self, sock, psk=None, insecure=False):
        self.sock = sock
        self.encrypted = False
        self._tx = None
        self._rx = None
        self._tx_seq = 0
        self._rx_seq = 0
        self._rx_buf = bytearray()

        if psk is not None:
            self._handshake(psk)
        elif not insecure:
            raise ValueError(
                "No netdbg key found (run scripts/keygen.py, set NETDBG_KEY, "
                "pass --key, or pass --insecure for plaintext)"
            )

    def _handshake(self, psk):
        cli_priv = X25519PrivateKey.generate()
        cli_pub = cli_priv.public_key().public_bytes(
            encoding=serialization.Encoding.Raw,
            format=serialization.PublicFormat.Raw,
        )
        cli_nonce = os.urandom(16)
        ch = RFS_MAGIC + cli_pub + cli_nonce
        self.sock.sendall(ch)

        sh = _recv_exact(self.sock, 84)
        if sh[:4] != RFS_MAGIC:
            raise ConnectionError("server did not respond with RFS1 handshake (is it running encrypted build?)")
        srv_pub = sh[4:36]
        srv_nonce = sh[36:52]
        srv_auth_got = sh[52:84]

        ss = cli_priv.exchange(X25519PublicKey.from_public_bytes(srv_pub))
        if ss == b"\x00" * 32:
            raise ConnectionError("invalid X25519 shared secret")

        salt = cli_nonce + srv_nonce
        ikm = psk + ss
        okm = HKDF(
            algorithm=hashes.SHA256(),
            length=64,
            salt=salt,
            info=RFS_INFO,
        ).derive(ikm)
        s2c_key, c2s_key = okm[:32], okm[32:]

        transcript = ch + srv_pub + srv_nonce
        srv_auth_exp = hmac.new(s2c_key, transcript, hashlib.sha256).digest()
        if not hmac.compare_digest(srv_auth_got, srv_auth_exp):
            raise PermissionError("server authentication failed (wrong netdbg_key?)")

        cli_auth = hmac.new(c2s_key, transcript, hashlib.sha256).digest()
        self.sock.sendall(cli_auth)

        self._tx = ChaCha20Poly1305(c2s_key)
        self._rx = ChaCha20Poly1305(s2c_key)
        self._tx_seq = 0
        self._rx_seq = 0
        self.encrypted = True

    def send_all(self, data):
        if isinstance(data, str):
            data = data.encode()
        if not self.encrypted:
            self.sock.sendall(data)
            return
        mv = memoryview(data)
        for off in range(0, len(mv), MAX_FRAME):
            chunk = bytes(mv[off : off + MAX_FRAME])
            flen = len(chunk)
            nonce = b"\x00\x00\x00\x00" + struct.pack(">Q", self._tx_seq)
            aad = struct.pack(">IQ", flen, self._tx_seq)
            ct = self._tx.encrypt(nonce, chunk, aad)
            self.sock.sendall(struct.pack(">I", flen) + ct)
            self._tx_seq += 1

    def recv(self, n=4096):
        if not self.encrypted:
            return self.sock.recv(n)
        if not self._rx_buf:
            try:
                hdr = _recv_exact(self.sock, 4)
            except ConnectionError:
                return b""
            (flen,) = struct.unpack(">I", hdr)
            if flen > MAX_FRAME:
                raise ConnectionError(f"invalid frame length {flen}")
            ct = _recv_exact(self.sock, flen + TAG_LEN)
            nonce = b"\x00\x00\x00\x00" + struct.pack(">Q", self._rx_seq)
            aad = struct.pack(">IQ", flen, self._rx_seq)
            pt = self._rx.decrypt(nonce, ct, aad)
            self._rx_seq += 1
            self._rx_buf.extend(pt)
        out = bytes(self._rx_buf[:n])
        del self._rx_buf[:n]
        return out

    def settimeout(self, t):
        self.sock.settimeout(t)

    def close(self):
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()
