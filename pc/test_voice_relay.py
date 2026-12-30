import asyncio
import http.client
import json
import socket
from pathlib import Path
import ssl
import tempfile
import threading
import time
import unittest
import voice_relay

class RelayTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.settings = voice_relay.setup(cls.temporary.name, '127.0.0.1')
        cls.settings['port'] = 0
        cls.source_done = threading.Event()
        cls.continue_speech = threading.Event()
        async def generator(text, voice):
            if text == 'provider unavailable':
                raise ConnectionError('test provider offline')
            if text == 'provider timeout':
                raise TimeoutError()
            if text == 'empty audio':
                return
            if text == 'paced':
                yield b'a' * (voice_relay.PLAYBACK_LEAD_BYTES + voice_relay.MP3_BYTES_PER_SECOND)
                return
            yield b'first-mp3-chunk'
            if text == 'incomplete':
                raise ConnectionError('test connection lost')
            if text == 'disconnect':
                try:
                    await asyncio.to_thread(cls.continue_speech.wait, 2)
                    for _ in range(32):
                        yield b'a' * 16384
                finally:
                    cls.source_done.set()
                return
            yield b'second-mp3-chunk'
        cls.server = voice_relay.create_server(cls.settings,generator)
        cls.port = cls.server.server_address[1]
        cls.thread = threading.Thread(target=cls.server.serve_forever,daemon=True)
        cls.thread.start()
        cls.context = ssl.create_default_context(cafile=cls.settings['certificate'])
    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown(); cls.server.server_close(); cls.thread.join(); cls.temporary.cleanup()
    def request(self, body, token=None):
        connection = http.client.HTTPSConnection('127.0.0.1',self.port,context=self.context,timeout=3)
        headers = {'Content-Type':'application/json'}
        if token is not None: headers['X-StickS3-Token'] = token
        connection.request('POST','/speech',json.dumps(body),headers)
        response = connection.getresponse()
        result = response.status,response.read(),response.getheader('Content-Type')
        connection.close()
        return result
    def test_https_stream_preserves_all_audio(self):
        status, audio, content_type = self.request({'text':'hello'},self.settings['token'])
        self.assertEqual(status,200); self.assertEqual(content_type,'audio/mpeg')
        self.assertEqual(audio,b'first-mp3-chunksecond-mp3-chunk')
    def test_missing_and_wrong_tokens_are_rejected(self):
        for token in (None,'not-the-token'):
            self.assertEqual(self.request({'text':'hello'},token)[0],403)
    def test_invalid_voice_is_rejected(self):
        self.assertEqual(self.request({'text':'hello','voice':'unexpected'},self.settings['token'])[0],400)
    def test_oversized_and_blank_text_are_rejected(self):
        for text in ('',' ' * 10,'x' * 4097):
            self.assertEqual(self.request({'text':text},self.settings['token'])[0],400)
    def test_untrusted_certificate_is_rejected(self):
        connection = http.client.HTTPSConnection('127.0.0.1',self.port,context=ssl.create_default_context(),timeout=3)
        with self.assertRaises(ssl.SSLCertVerificationError):
            connection.request('GET','/health')
        connection.close()
    def test_setup_preserves_existing_credentials(self):
        self.assertEqual(voice_relay.setup(self.temporary.name),self.settings | {'port':18765})
    def test_failures_before_audio_are_reported_and_next_request_works(self):
        for prompt, status in [('provider unavailable',502), ('provider timeout',504), ('empty audio',502)]:
            self.assertEqual(self.request({'text':prompt},self.settings['token'])[0],status)
        self.assertEqual(self.request({'text':'hello'},self.settings['token'])[0],200)
    def test_partial_provider_audio_is_marked_incomplete(self):
        with self.assertRaises(http.client.IncompleteRead):
            self.request({'text':'incomplete'},self.settings['token'])
        self.assertEqual(self.request({'text':'hello'},self.settings['token'])[0],200)
    def test_client_disconnect_finishes_source_and_releases_capacity(self):
        self.source_done.clear()
        self.continue_speech.clear()
        connection = http.client.HTTPSConnection('127.0.0.1',self.port,context=self.context,timeout=3)
        connection.request('POST','/speech',json.dumps({'text':'disconnect'}),
                           {'X-StickS3-Token':self.settings['token']})
        with connection.getresponse() as response:
            self.assertEqual(response.read(1), b'f')
            self.assertEqual(self.request({'text':'hello'},self.settings['token'])[0],503)
        connection.close()
        self.continue_speech.set()
        self.assertTrue(self.source_done.wait(3))
        for _ in range(30):
            status, _, _ = self.request({'text':'hello'},self.settings['token'])
            if status == 200:
                break
            threading.Event().wait(0.02)
        self.assertEqual(status,200)
    def test_health_remains_available_while_another_client_connects(self):
        with socket.create_connection(('127.0.0.1',self.port),timeout=2):
            connection = http.client.HTTPSConnection('127.0.0.1',self.port,context=self.context,timeout=2)
            try:
                connection.request('GET','/health')
                with connection.getresponse() as response:
                    self.assertEqual(response.status,200)
                    self.assertTrue(json.loads(response.read())['ready'])
            finally:
                connection.close()
    def test_audio_beyond_the_initial_lead_is_paced(self):
        started = time.monotonic()
        status, data, _ = self.request({'text':'paced'},self.settings['token'])
        self.assertEqual(status,200)
        self.assertEqual(len(data),voice_relay.PLAYBACK_LEAD_BYTES + voice_relay.MP3_BYTES_PER_SECOND)
        self.assertGreaterEqual(time.monotonic() - started,0.9)

if __name__ == '__main__':
    unittest.main()
