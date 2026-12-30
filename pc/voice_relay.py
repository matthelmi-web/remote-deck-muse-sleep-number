"""Private HTTPS relay for free Microsoft neural speech on this StickS3."""
from __future__ import annotations
import argparse
import asyncio
from contextlib import aclosing
import datetime as dt
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import ipaddress
import json
from pathlib import Path
import queue
import secrets
import socket
import ssl
import sys
import threading
import time

ROOT = Path(__file__).resolve().parent
CONFIG = ROOT / '.secrets/voice_relay.json'
VOICES = ('en-US-ChristopherNeural', 'en-US-AndrewMultilingualNeural', 'en-US-GuyNeural', 'en-US-AriaNeural', 'en-US-EmmaMultilingualNeural')
MAX_AUDIO_BYTES = 2 * 1024 * 1024
# The provider requests 24 kHz mono MP3 at 48 kb/s. Allow three seconds of
# lead for Wi-Fi jitter, then feed the stick at its playback rate.
MP3_BYTES_PER_SECOND = 6000
PLAYBACK_LEAD_BYTES = 3 * MP3_BYTES_PER_SECOND

def local_ip():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as connection:
        connection.connect(('1.1.1.1', 443))
        return connection.getsockname()[0]

def _log(msg: str) -> None:
    if sys.stdout is not None:
        try:
            print(msg, flush=True)
        except OSError:
            pass

def setup(directory=None, address=None):
    folder = Path(directory) if directory else CONFIG.parent
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / 'voice_relay.json'
    if path.exists():
        return json.loads(path.read_text(encoding='utf-8'))
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.x509.oid import NameOID
    address = address or local_ip()
    key = ec.generate_private_key(ec.SECP256R1())
    subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, 'StickS3 Voice Relay')])
    now = dt.datetime.now(dt.timezone.utc)
    certificate = (x509.CertificateBuilder().subject_name(subject).issuer_name(subject)
        .public_key(key.public_key()).serial_number(x509.random_serial_number())
        .not_valid_before(now - dt.timedelta(days=1)).not_valid_after(now + dt.timedelta(days=730))
        .add_extension(x509.SubjectAlternativeName([x509.IPAddress(ipaddress.ip_address(address)), x509.DNSName(socket.gethostname())]), critical=False)
        .add_extension(x509.BasicConstraints(ca=True, path_length=0), critical=True)
        .sign(key, hashes.SHA256()))
    (folder / 'voice_relay_key.pem').write_bytes(key.private_bytes(serialization.Encoding.PEM,
        serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
    (folder / 'voice_relay_cert.pem').write_bytes(certificate.public_bytes(serialization.Encoding.PEM))
    (folder / 'voice_relay_cert.der').write_bytes(certificate.public_bytes(serialization.Encoding.DER))
    settings = {'address':address,'port':18765,'token':secrets.token_hex(24),
                'key':str(folder / 'voice_relay_key.pem'),'certificate':str(folder / 'voice_relay_cert.pem'),
                'certificate_der':str(folder / 'voice_relay_cert.der'),'voice':VOICES[0]}
    path.write_text(json.dumps(settings, indent=2), encoding='utf-8')
    return settings

def _google_tts_chunks(text: str):
    import urllib.parse, urllib.request
    cleaned = ' '.join(text.replace('*', '').replace('_', '').replace('`', '').replace('#', '').split())
    words = cleaned.split(' ')
    chunks, cur = [], ''
    for w in words:
        if not cur:
            cur = w
        elif len(cur) + 1 + len(w) <= 180:
            cur += ' ' + w
        else:
            chunks.append(cur)
            cur = w
    if cur:
        chunks.append(cur)
    for host, client in (('translate.googleapis.com', 'gtx'), ('translate.google.com', 'tw-ob')):
        out = []
        ok = True
        for ch in chunks:
            q = urllib.parse.quote(ch)
            url = f'https://{host}/translate_tts?ie=UTF-8&client={client}&tl=en&q={q}'
            req = urllib.request.Request(url, headers={'User-Agent': 'Mozilla/5.0'})
            try:
                with urllib.request.urlopen(req, timeout=8) as resp:
                    data = resp.read()
                    if resp.status != 200 or not data:
                        ok = False; break
                    out.append(data)
            except Exception:
                ok = False; break
        if ok and out:
            return out
    raise RuntimeError('All speech providers unavailable')

async def synthesize(text, voice):
    emitted = False
    try:
        import edge_tts
        speech = edge_tts.Communicate(text, voice, rate='+0%', connect_timeout=5, receive_timeout=8)
        async with aclosing(speech.stream()) as packets:
            async for packet in packets:
                if packet['type'] == 'audio' and packet['data']:
                    emitted = True
                    yield packet['data']
        if emitted:
            return
    except Exception:
        if emitted:
            raise
    for chunk in await asyncio.to_thread(_google_tts_chunks, text):
        yield chunk

def produce_audio(generator, text, voice, packets):
    """Finish or time out the upstream request even when the stick disconnects."""
    async def collect():
        total = 0
        loop = asyncio.get_running_loop()
        async with asyncio.timeout(45), asyncio.timeout(10) as idle:
            async with aclosing(generator(text, voice)) as source:
                async for audio in source:
                    if not audio:
                        continue
                    total += len(audio)
                    if total > MAX_AUDIO_BYTES:
                        raise ValueError('Audio size limit')
                    packets.put(audio)
                    idle.reschedule(loop.time() + 10)
        if not total:
            raise ValueError('Empty audio')
    try:
        asyncio.run(collect())
    except TimeoutError:
        packets.put(504)
    except Exception:
        packets.put(502)
    else:
        packets.put(200)

class RelayServer(ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        if not isinstance(sys.exc_info()[1], OSError):
            super().handle_error(request, client_address)

def create_server(settings, generator=synthesize):
    capacity = threading.BoundedSemaphore(1)
    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'
        server_version = 'StickS3Voice/2'
        def setup(self):
            self.request.settimeout(8)
            self.request.do_handshake()
            super().setup()
        def log_message(self, *_):
            pass  # Never log note/reply text, headers, or credentials.
        def result(self, status, payload):
            data = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header('Content-Type','application/json')
            self.send_header('Content-Length',str(len(data)))
            self.send_header('Connection','close')
            self.end_headers()
            self.wfile.write(data)
            self.close_connection = True
        def do_GET(self):
            self.result(200 if self.path == '/health' else 404,
                        {'ready':True,'provider':'Microsoft neural voice','ai_voice':True} if self.path == '/health' else {'error':'not found'})
        def do_POST(self):
            self.connection.settimeout(8)
            if self.path != '/speech':
                self.result(404,{'error':'not found'}); return
            token = self.headers.get('X-StickS3-Token','')
            if not hmac.compare_digest(token,settings['token']):
                self.result(403,{'error':'unauthorized'}); return
            try:
                length = int(self.headers.get('Content-Length','0'))
                if not 0 < length <= 20000:
                    self.result(413,{'error':'request size'}); return
                data = json.loads(self.rfile.read(length))
                text, voice = data.get('text'), data.get('voice',settings['voice'])
                if not isinstance(text,str) or not text.strip() or len(text) > 4096 or voice not in VOICES:
                    self.result(400,{'error':'invalid text or voice'}); return
            except (ValueError, UnicodeError, AttributeError, OSError):
                self.result(400,{'error':'invalid request'}); return
            if not capacity.acquire(blocking=False):
                self.result(503,{'error':'speech busy'}); return
            packets = queue.SimpleQueue()
            producer = threading.Thread(target=produce_audio, args=(generator, text, voice, packets), daemon=True)
            total = 0
            outcome = 'provider_error'
            started = time.monotonic()
            try:
                producer.start()
                while True:
                    packet = packets.get()
                    if isinstance(packet, int):
                        if packet == 200:
                            self.wfile.write(b'0\r\n\r\n')
                            outcome = 'complete'
                        else:
                            outcome = 'provider_timeout' if packet == 504 else 'provider_error'
                            if not total:
                                self.result(packet, {'error':'speech unavailable'})
                        break
                    if not total:
                        self.send_response(200)
                        self.send_header('Content-Type','audio/mpeg')
                        self.send_header('Transfer-Encoding','chunked')
                        self.send_header('Cache-Control','no-store')
                        self.send_header('Connection','close')
                        self.end_headers()
                        playback_start = time.monotonic()
                    for start in range(0, len(packet), 4096):
                        chunk = packet[start:start+4096]
                        due = playback_start + (total + len(chunk) - PLAYBACK_LEAD_BYTES) / MP3_BYTES_PER_SECOND
                        delay = due - time.monotonic()
                        if delay > 0:
                            time.sleep(delay)
                        self.wfile.write(f'{len(chunk):X}\r\n'.encode() + chunk + b'\r\n')
                        total += len(chunk)
            except OSError:
                outcome = 'client_disconnected'
            finally:
                self.close_connection = True
                if producer.ident is not None:
                    producer.join()
                capacity.release()
                stamp = dt.datetime.now(dt.timezone.utc).isoformat(timespec='seconds')
                _log(f'{stamp} speech {outcome} bytes={total} seconds={time.monotonic()-started:.2f}')
    server = RelayServer((settings['address'],settings['port']),Handler)
    server.daemon_threads = True
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(settings['certificate'],settings['key'])
    server.socket = context.wrap_socket(server.socket,server_side=True, do_handshake_on_connect=False)
    return server

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--setup',action='store_true')
    args = parser.parse_args()
    settings = setup()
    if args.setup:
        _log(f'Relay prepared at https://{settings["address"]}:{settings["port"]}; credentials remain private.')
        return
    _log(f'Free neural speech relay listening on https://{settings["address"]}:{settings["port"]}')
    create_server(settings).serve_forever()

if __name__ == '__main__':
    main()
