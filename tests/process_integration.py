"""Run with Python, psutil, pydicom and a DCMTK tools directory.

python tests/process_integration.py --relay <exe> --tools <DCMTK bin>
All DICOM files/logs are synthetic and confined to a temporary directory.
"""
import argparse
import concurrent.futures
import pathlib
import socket
import struct
import subprocess
import tempfile
import time

import psutil
from pydicom.dataset import FileDataset, FileMetaDataset
from pydicom.uid import ExplicitVRLittleEndian, SecondaryCaptureImageStorage, generate_uid


def wait_for(predicate, description, seconds=10):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.05)
    raise AssertionError("Timed out: " + description)


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def item(kind, data):
    return struct.pack("!BBH", kind, 0, len(data)) + data


def pdu(kind, data):
    return struct.pack("!BBI", kind, 0, len(data)) + data


def receive(sock):
    def exact(size):
        result = b""
        while len(result) < size:
            part = sock.recv(size - len(result))
            if not part:
                raise AssertionError("Unexpected connection close")
            result += part
        return result
    kind, _, size = struct.unpack("!BBI", exact(6))
    return kind, exact(size)


def association(port):
    sock = socket.create_connection(("127.0.0.1", port), timeout=10)
    fixed = struct.pack("!HH", 1, 0) + b"ANY_CALLED".ljust(16) + b"TEST".ljust(16) + bytes(32)
    context = bytes([1, 0, 0, 0])
    context += item(0x30, b"1.2.840.10008.1.1")
    context += item(0x40, b"1.2.840.10008.1.2")
    user = item(0x51, struct.pack("!I", 16384))
    user += item(0x52, b"1.2.826.0.1.3680043.10.999")
    sock.sendall(pdu(1, fixed + item(0x10, b"1.2.840.10008.3.1.1.1") + item(0x20, context) + item(0x50, user)))
    assert receive(sock)[0] == 2, "Association was not accepted"
    return sock


def release(sock):
    sock.sendall(pdu(5, bytes(4)))
    assert receive(sock)[0] == 6
    sock.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--relay", type=pathlib.Path, required=True)
    parser.add_argument("--tools", type=pathlib.Path, required=True)
    args = parser.parse_args()
    relay = str(args.relay.resolve())
    suffix = ".exe" if args.relay.suffix == ".exe" else ""
    tool = lambda name: str((args.tools / (name + suffix)).resolve())
    processes, sockets, logs = [], [], []
    with tempfile.TemporaryDirectory(prefix="relay-test-") as temp:
        folder = pathlib.Path(temp)

        def start(command):
            log = open(folder / f"process-{len(logs)}.log", "wb")
            logs.append(log)
            proc = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
            processes.append(proc)
            return proc

        def children(proc):
            active = []
            for child in psutil.Process(proc.pid).children():
                try:
                    if child.is_running() and child.status() != psutil.STATUS_ZOMBIE:
                        active.append(child)
                except psutil.NoSuchProcess:
                    pass
            return active

        def listening(port):
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                    return True
            except OSError:
                return False

        def echo(port):
            result = subprocess.run([tool("echoscu"), "-ta", "5", "-td", "5",
                                     "127.0.0.1", str(port)], capture_output=True, timeout=15)
            assert result.returncode == 0, result.stderr.decode(errors="replace")

        try:
            help_text = subprocess.check_output([relay, "--help"], text=True)
            assert "max-associations=8" in help_text
            for value in ("0", "-1", "abc", "1.5", "9999999999999999999999"):
                result = subprocess.run([relay, "15002", "localhost", "15003", "DEST", "RELAY", value],
                                        capture_output=True, timeout=5)
                assert result.returncode != 0, value

            destination, port = free_port(), free_port()
            start([tool("storescp"), "--fork", "--ignore", str(destination)])
            wait_for(lambda: listening(destination), "destination listener")
            parent = start([relay, str(port), "127.0.0.1", str(destination), "DEST", "RELAY", "2"])
            wait_for(lambda: listening(port), "relay listener")
            wait_for(lambda: not children(parent), "startup probe cleanup")

            first = association(port)
            sockets.append(first)
            wait_for(lambda: len(children(parent)) == 1, "first child")
            first_child = children(parent)[0]
            second = association(port)
            sockets.append(second)
            wait_for(lambda: len(children(parent)) == 2, "two independent children")
            queued = start([tool("echoscu"), "-ta", "10", "127.0.0.1", str(port)])
            time.sleep(0.5)
            assert queued.poll() is None, "Connection bypassed the process cap"
            assert len(children(parent)) == 2
            first_child.kill()
            assert queued.wait(timeout=10) == 0, "Crashed child did not free its slot"
            assert parent.poll() is None
            release(second)  # The other association survives the sibling's crash.
            first.close()
            wait_for(lambda: not children(parent), "child cleanup after release/crash")
            echo(port)

            # Invalid negotiation must only affect its child.
            with socket.create_connection(("127.0.0.1", port), timeout=5) as malformed:
                malformed.sendall(pdu(0xFF, bytes(4)))
            echo(port)

            meta = FileMetaDataset()
            meta.TransferSyntaxUID = ExplicitVRLittleEndian
            meta.MediaStorageSOPClassUID = SecondaryCaptureImageStorage
            meta.MediaStorageSOPInstanceUID = generate_uid()
            meta.ImplementationClassUID = generate_uid()
            dataset = FileDataset(str(folder / "test.dcm"), {}, file_meta=meta, preamble=bytes(128))
            dataset.SOPClassUID = meta.MediaStorageSOPClassUID
            dataset.SOPInstanceUID = meta.MediaStorageSOPInstanceUID
            dataset.PatientName = "Synthetic^Concurrency"
            dataset.PatientID = "TEST"
            dataset.StudyInstanceUID = generate_uid()
            dataset.SeriesInstanceUID = generate_uid()
            dataset.Modality = "OT"
            dataset.Rows = dataset.Columns = 512
            dataset.SamplesPerPixel = 1
            dataset.PhotometricInterpretation = "MONOCHROME2"
            dataset.BitsAllocated = dataset.BitsStored = 8
            dataset.HighBit = 7
            dataset.PixelRepresentation = 0
            dataset.PixelData = bytes(512 * 512)
            dataset.save_as(folder / "test.dcm", enforce_file_format=True)

            def store(_):
                result = subprocess.run([tool("storescu"), "-ta", "10", "-td", "10", "127.0.0.1",
                                         str(port), str(folder / "test.dcm")], capture_output=True, timeout=20)
                assert result.returncode == 0, result.stderr.decode(errors="replace")
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as executor:
                list(executor.map(store, range(12)))
            wait_for(lambda: not children(parent), "cleanup after concurrent stores")

            # Omitting the final argument must allow exactly eight children.
            default_port = free_port()
            default_parent = start([relay, str(default_port), "127.0.0.1", str(destination)])
            wait_for(lambda: listening(default_port), "default listener")
            wait_for(lambda: not children(default_parent), "default probe cleanup")
            for _ in range(8):
                sockets.append(association(default_port))
            wait_for(lambda: len(children(default_parent)) == 8, "default eight children")
            queued_default = start([tool("echoscu"), "-ta", "10", "127.0.0.1", str(default_port)])
            time.sleep(0.5)
            assert queued_default.poll() is None
            assert len(children(default_parent)) == 8
            release(sockets[-1])
            assert queued_default.wait(timeout=10) == 0
            for sock in sockets[2:-1]:
                release(sock)
            wait_for(lambda: not children(default_parent), "default children reaped")
            print("PASS: argument validation, concurrent associations, cap=2, default cap=8, "
                  "crash isolation/recovery, malformed request, 12 concurrent C-STOREs, child cleanup")
        except Exception:
            for log in logs:
                log.flush()
                print(pathlib.Path(log.name).read_text(errors="replace"))
            raise
        finally:
            for sock in sockets:
                sock.close()
            # Snapshot descendants before terminating parents, including destination children.
            descendants = []
            for proc in processes:
                if proc.poll() is None:
                    try:
                        descendants.extend(psutil.Process(proc.pid).children(recursive=True))
                    except psutil.NoSuchProcess:
                        pass
                    proc.terminate()
            for child in descendants:
                try:
                    child.terminate()
                except psutil.NoSuchProcess:
                    pass
            for proc in processes:
                proc.wait(timeout=10)
            psutil.wait_procs(descendants, timeout=10)
            for log in logs:
                log.close()


if __name__ == "__main__":
    main()
