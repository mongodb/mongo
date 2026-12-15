import io
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import MagicMock, patch

from macos_notary import _verify_detached_signature, sign_with_retry


class NotaryClientSignatureTest(unittest.TestCase):
    def test_requires_signature_packets_and_verification_status(self) -> None:
        packets = b"# off=0 ctb=88 tag=2 hlen=2 plen=94\n"
        valid_signature = b"[GNUPG:] VALIDSIG fingerprint\n"
        cases = (
            (packets, 0, valid_signature, True),
            (b"", 0, valid_signature, False),
            (packets, 0, b"", False),
            (packets, 1, valid_signature, False),
        )
        with tempfile.TemporaryDirectory() as tmp:
            signature = Path(tmp) / "client.zip.sig"
            signature.write_bytes(b"signature fixture")
            archive = Path(tmp) / "client.zip"
            for packet_output, verify_code, verify_output, expected in cases:
                with (
                    self.subTest(packet_output=packet_output, verify_output=verify_output),
                    patch(
                        "macos_notary.subprocess.run",
                        side_effect=[
                            subprocess.CompletedProcess([], 0, packet_output),
                            subprocess.CompletedProcess([], 0),
                            subprocess.CompletedProcess([], verify_code, verify_output),
                        ],
                    ) as run,
                ):
                    self.assertEqual(
                        expected,
                        _verify_detached_signature("gpg", b"public key", signature, archive),
                    )
                    if packet_output:
                        self.assertEqual(
                            run.call_args.args[0][-3:], ["--verify", "-", str(archive)]
                        )
                    else:
                        self.assertEqual(run.call_count, 1)


class NotarySubmissionTest(unittest.TestCase):
    def test_retries_only_apple_submission_error(self) -> None:
        transient_error = (
            "CurrentStatus:ErrorSubmitting Error:submit the file to Apple: notary submit request: "
            "notary v2 api error status code: 500 response body: Internal Server Error"
        )
        cases = (
            ([(1, transient_error), (0, "notarized")], 0, 2),
            ([(1, transient_error), (1, transient_error)], 1, 2),
            ([(1, "CurrentStatus:Invalid Error:invalid signature")], 1, 1),
            ([(0, "notarized")], 0, 1),
        )
        for results, expected_exit_code, attempts in cases:
            with self.subTest(results=results), tempfile.TemporaryDirectory() as tmp:
                output = Path(tmp) / "signed.tgz"
                results_iter = iter(results)

                def sign(*args: object, **kwargs: object) -> MagicMock:
                    # A retry must never see the previous attempt's partial output.
                    self.assertFalse(output.exists())
                    output.touch()
                    exit_code, log = next(results_iter)
                    process = MagicMock()
                    process.__enter__.return_value = process
                    process.stdout = io.StringIO(log + "\n")
                    process.wait.return_value = exit_code
                    return process

                with patch("macos_notary.subprocess.Popen", side_effect=sign) as run:
                    with patch("macos_notary.time.sleep") as sleep:
                        result = sign_with_retry(["macnotary"], os.environ.copy(), output)
                self.assertEqual(result, expected_exit_code)
                self.assertEqual(run.call_count, attempts)
                self.assertEqual(sleep.call_count, attempts - 1)


if __name__ == "__main__":
    unittest.main()
