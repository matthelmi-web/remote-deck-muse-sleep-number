"""Transfer local relay trust settings to Muse over an explicit USB serial port."""
import argparse
import base64
import json
from pathlib import Path
import time
import serial
from serial.tools.list_ports import comports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', required=True, help='Waveshare ESP32-S3 USB serial port')
    port = parser.parse_args().port
    if not any(p.device.lower() == port.lower() and (p.vid, p.pid) == (0x303a, 0x1001)
               for p in comports()):
        raise SystemExit('Select the ESP32-S3 native USB port.')
    settings = json.loads((Path(__file__).resolve().parent / '.secrets/voice_relay.json').read_text())
    cert = base64.b64encode(Path(settings['certificate_der']).read_bytes()).decode('ascii')
    commands = [
        (f'tts.relay=https://{settings["address"]}:{settings["port"]}/speech', 'url'),
        (f'tts.token={settings["token"]}', 'token'),
        ('tts.cert=' + cert, 'cert'),
        ('tts.voice=' + settings['voice'], 'voice'),
        ('tts.enabled=1', 'enabled'),
    ]
    if any(len(c.encode()) > 1023 or '\n' in c or '\r' in c for c, _ in commands):
        raise SystemExit('Unexpected local configuration size or line break.')
    with serial.Serial(port=None, baudrate=115200, timeout=0.2, write_timeout=2) as dev:
        dev.port = port
        dev.dtr = dev.rts = False
        dev.open()
        def request(command, expected):
            dev.reset_input_buffer()
            dev.write(('>' + command + '\n').encode())
            stop = time.monotonic() + 3
            buf = bytearray()
            while time.monotonic() < stop:
                buf.extend(dev.read(2048))
                if expected.encode() in buf:
                    return True
            return False
        if not request('tts.status', '@tts.status '):
            raise SystemExit('Open the Muse tts8 application first. No settings sent.')
        for command, field in commands:
            if not request(command, '@tts.' + field + ' saved'):
                raise SystemExit('Missing acknowledgement for ' + field + '. Check Muse and retry.')
    print('Muse acknowledged the relay settings. Keep the .secrets directory private.')


if __name__ == '__main__':
    main()
