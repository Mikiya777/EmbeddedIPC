"""Exercise the deployment command with an isolated local SSH substitute."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class DeployTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        scripts = self.root / "scripts"
        scripts.mkdir()
        for name in ("build_artifacts.sh", "deploy.sh"):
            shutil.copy2(ROOT / "scripts" / name, scripts / name)
        self.board = self.root / "board files' directory"
        self.board.mkdir()
        bin_dir = self.root / "bin"
        bin_dir.mkdir()
        self.command_log = self.root / "ssh-called"
        ssh = bin_dir / "ssh"
        ssh.write_text("""#!/bin/sh
set -eu
if [ "$1" = -S ]; then shift 2; fi
test "$#" = 2
printf '%s\n' "$1" >> "$TEST_SSH_LOG"
if [ -n "${TEST_CORRUPT:-}" ]; then
    cat > /dev/null
    printf bad | sh -c "$2"
else
    sh -c "$2"
fi
""")
        ssh.chmod(0o755)
        if not shutil.which("sha256sum"):
            sha = bin_dir / "sha256sum"
            sha.write_text("#!/bin/sh\nexec shasum -a 256\n")
            sha.chmod(0o755)
        self.env = dict(os.environ, PATH=f"{bin_dir}{os.pathsep}{os.environ['PATH']}",
                        TARGET_DIR=str(self.board), TEST_SSH_LOG=str(self.command_log),
                        EMBEDDEDIPC_BOARD_SOCKET=str(self.root / "board.sock"))
        self.script = scripts / "deploy.sh"

    def executable(self, profile, name, data):
        directory = self.root / "build" / f"rk3568-debian10{profile}"
        directory.mkdir(parents=True, exist_ok=True)
        binary = directory / name
        binary.write_bytes(data)
        binary.chmod(0o755)
        return binary

    def deploy(self, *args):
        return subprocess.run(["bash", str(self.script), *args], env=self.env,
                              text=True, capture_output=True, timeout=10)

    def manifest(self, binary):
        sha = hashlib.sha256(binary.read_bytes()).hexdigest()
        (binary.parent / "artifacts.sha256").write_text(f"{sha}  {binary.name}\n")
        return sha

    def test_rtmp_deploy_uses_selected_profile_and_reports_identity(self):
        self.executable("-mpp", "ipc_record", b"wrong variant")
        binary = self.executable("-mpp-rtmp", "ipc_record", b"rtmp variant")
        sha = self.manifest(binary)
        result = self.deploy("--profile", "rtmp")
        self.assertEqual(result.returncode, 0, result.stderr)
        target = self.board / f"ipc_record-{sha}"
        self.assertEqual(target.read_bytes(), b"rtmp variant")
        self.assertIn(f"DEPLOYED_PATH={target}", result.stdout)
        self.assertIn(f"DEPLOYED_SHA256={sha}", result.stdout)

    def test_build_manifest_mismatch_refuses_before_upload(self):
        binary = self.executable("-mpp", "ipc_record", b"before")
        self.manifest(binary)
        binary.write_bytes(b"new bytes")
        self.assertNotEqual(self.deploy("--profile", "mpp").returncode, 0)
        self.assertFalse(self.command_log.exists())

    def test_corrupt_upload_leaves_existing_program(self):
        self.executable("", "ipc_test", b"new")
        target = self.board / "ipc_test"
        target.write_bytes(b"old")
        self.env["TEST_CORRUPT"] = "1"
        self.assertNotEqual(self.deploy().returncode, 0)
        self.assertEqual(target.read_bytes(), b"old")
        self.assertEqual(list(self.board.iterdir()), [target])

    def test_legacy_deploy_uses_unversioned_capture_executable(self):
        self.executable("", "ipc_test", b"legacy")
        result = self.deploy()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.board / "ipc_test").read_bytes(), b"legacy")


if __name__ == "__main__":
    unittest.main()
