# In-memory DICOM relay

Small C++ relay using DCMTK, with one independent child process per association.


All arguments are optional and positional:

```text
dicom_relay [listen-port] [destination-host] [destination-port] [called-AET] [calling-AET] [max-associations]
```

Example:

```text
dicom_relay 15333 127.0.0.1 15003 HEPPLUS RELAY 8
```

The final argument defaults to `8` and must be a positive integer. It limits
concurrent child processes (including connections still negotiating). Each child
owns one inbound/outbound association pair and exits when that association ends.
Windows launches a new process with the accepted socket; Linux uses `fork()`.
The parent reaps exited children, including crashed children, and reuses their slots.
When all slots are occupied, additional connections wait in the operating system's
TCP backlog; clients may time out or fail to connect if the wait/backlog is too long.
Even a limit of `1` uses a separate child process.

The listener accepts any incoming calling/called AE title. Like storescp's
promiscuous mode, it does not restrict SOP classes to a built-in list. It opens
an outbound association when an inbound association arrives, proposing the same
SOP classes and transfer syntaxes. Only presentation contexts accepted by the
destination are accepted upstream, using exactly the destination's chosen syntax.
Compressed pixel data therefore does not need decoding or transcoding.

Each complete instance is received into RAM, immediately sent on the outbound
association, and freed after the destination responds. There are no image files,
temporary image files, disk queues, or retries. This is instance-by-instance
forwarding, not byte streaming while an instance is still arriving. Memory must
accommodate one complete instance per active transfer, plus each child's overhead.
The operating system can still page process memory.

The sender gets the destination's C-STORE status (including warnings/failures).
A forwarding transport failure returns a failure status when possible and aborts
the association. If the destination cannot connect, the incoming association is
aborted. No success is reported for a failed forward. Lost responses can leave
delivery uncertain; there is no retry or deduplication mechanism.

Each child handles its association sequentially, with a 60-second
network/DIMSE timeout. Multiple associations run concurrently and a child failure
does not terminate the listener or sibling associations. C-ECHO is answered locally after outbound negotiation;
other commands besides C-STORE are unsupported. There is no TLS or authentication.
The listening socket is available on network interfaces, not just loopback.

Validation: Windows Release build and `tests/process_integration.py`, covering
simultaneous associations, explicit limit 2 and default limit 8, queued connections,
child crash isolation and slot recovery, malformed negotiation, child cleanup,
argument validation, and 12 synthetic Secondary Capture C-STORE transfers against
a DCMTK `storescp --fork --ignore` destination (no destination image files).
The integration test needs Python with `psutil` and `pydicom` and DCMTK's command-line tools:

```powershell
python tests\process_integration.py --relay build-win\Release\dicom_relay.exe --tools C:\local\dcmtk-3.6.8\vs2022\bin
```


## Build linux
Linux uses DCMTK development package (libdcmtk-dev).

On Ubuntu/Debian, install dependencies and build from the checkout in a Linux shell:

```sh
sudo apt-get update
sudo apt-get install build-essential cmake ninja-build libdcmtk-dev libnsl-dev
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux
#run
./build-linux/dicom_relay
```

## Build devcontainer
Dev Containers (VS Code extension compatible) 
Open this workspace and choose **Dev Containers: Reopen
in Container**. The `.devcontainer` configuration installs the Ubuntu 24.04
toolchain and DCMTK, then configures and compiles automatically. In its terminal:

```sh
cmake --build build-linux
# run
./build-linux/dicom_relay
```

## Build windows
Provide dcmtk libraries at
`C:\local\dcmtk-3.6.8`

For a custom DCMTK installation, set CMake's `DCMTK_DIR` to the directory containing
its `DCMTKConfig.cmake`. Compatibility code handles the older association API used
by DCMTK 3.6.7 packages as well as the installed Windows 3.6.8 API.

The Windows build uses Visual Studio 2022 x64 and the static MT DCMTK libraries and zlib.
Override the distribution location with `-DDCMTK_ROOT=C:/path/to/dcmtk` if needed.

From PowerShell in the source directory

```powershell
cmake -S . -B build-win -A x64
cmake --build build-win --config Release
.\build-win\Release\dicom_relay.exe
```


