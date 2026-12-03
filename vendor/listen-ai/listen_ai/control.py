import asyncio
import errno
import os
import socket
import struct

ADDRESS = f"\0listen-ai-{os.getuid()}"
COMMANDS = {"cancel", "pause"}


async def read_stdin(pipe, clear_history) -> None:
    reader = asyncio.StreamReader(limit=128)
    loop = asyncio.get_running_loop()
    transport, _ = await loop.connect_read_pipe(lambda: asyncio.StreamReaderProtocol(reader), pipe)
    try:
        async for line in reader:
            if line.strip() == b"clear-history":
                clear_history()
    finally:
        transport.close()


async def serve(on_command):
    async def handle(reader, writer):
        try:
            peer = writer.get_extra_info("socket")
            credentials = peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12)
            _, uid, _ = struct.unpack("3i", credentials)
            if uid != os.getuid():
                return
            request = (await asyncio.wait_for(reader.readline(), 2)).strip()
            if request in (b"cancel", b"pause"):
                writer.write(on_command(request.decode()).encode() + b"\n")
                await writer.drain()
        except (OSError, TimeoutError, ValueError):
            pass
        finally:
            writer.close()

    try:
        return await asyncio.start_unix_server(handle, path=ADDRESS, limit=128)
    except OSError as exc:
        if exc.errno == errno.EADDRINUSE:
            raise RuntimeError("Ya hay una sesión de Listen AI activa para este usuario.") from exc
        raise


def send(command: str) -> str:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(3)
        try:
            client.connect(ADDRESS)
        except (ConnectionRefusedError, FileNotFoundError) as exc:
            raise RuntimeError("No hay una sesión activa de Listen AI.") from exc
        credentials = client.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12)
        if struct.unpack("3i", credentials)[1] != os.getuid():
            raise RuntimeError("La sesión pertenece a otro usuario.")
        client.sendall(command.encode() + b"\n")
        with client.makefile("r", encoding="utf-8") as reply:
            result = reply.readline(1024).strip()
        if not result:
            raise RuntimeError("La sesión no respondió al comando.")
        return result
