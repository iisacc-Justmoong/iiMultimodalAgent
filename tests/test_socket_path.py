"""Check that a test-owned local socket fits under the CTest resource root."""
from pathlib import Path
import socket
import subprocess
import sys
import tempfile


def main():
    root = Path(__file__).resolve().parents[1] / 'resources' / '.state'
    temporary_root = Path(sys.argv[1]).resolve(strict=True)
    if root.resolve(strict=True) not in temporary_root.parents:
        raise ValueError('The socket fixture must remain under the resource state root')
    # This matches a real wire fixture's long per-test directory prefix.
    with tempfile.TemporaryDirectory(prefix='settings-wire-', dir=temporary_root) as directory:
        socket_path = Path(directory) / 's'
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
            server.bind(str(socket_path))
        socket_path.unlink()
        # Qt's user-only socket creates an additional private temporary
        # directory before listening, so the raw bind alone is insufficient.
        subprocess.run([sys.argv[2], str(socket_path)], check=True)


if __name__ == '__main__':
    main()
