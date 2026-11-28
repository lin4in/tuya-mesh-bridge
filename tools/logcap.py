"""Write the ESP board's logs to a file with timestamps, reconnecting if the board drops the connection.
Usage: .venv/bin/python tools/logcap.py <host> <seconds> <out.log>   (reads api_key from esphome/secrets.yaml)"""
import asyncio, pathlib, re, sys, time

from aioesphomeapi import APIClient, LogLevel

KEY = re.search(r'^api_key:\s*"(.*)"', (pathlib.Path(__file__).parent.parent / "esphome/secrets.yaml").read_text(), re.M).group(1)
HOST, SECONDS, OUT = sys.argv[1], float(sys.argv[2]), sys.argv[3]
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def stamp():
    return time.strftime("%H:%M:%S")


async def main():
    end = time.monotonic() + SECONDS
    with open(OUT, "a", buffering=1) as f:
        while time.monotonic() < end:
            c = APIClient(HOST, 6053, None, noise_psk=KEY)
            try:
                await c.connect(login=True)
                f.write(f"{stamp()} [capture] connected\n")
                lost = asyncio.Event()

                def on_log(m):
                    f.write(f"{stamp()} {ANSI.sub('', m.message.decode(errors='replace'))}\n")

                c.subscribe_logs(on_log, log_level=LogLevel.LOG_LEVEL_DEBUG)
                while time.monotonic() < end and not lost.is_set():
                    await asyncio.sleep(1)
                    try:
                        await asyncio.wait_for(c.device_info(), 10)  # keep-alive; raises when the link is gone
                    except Exception:
                        lost.set()
                if lost.is_set():
                    f.write(f"{stamp()} [capture] connection lost, reconnecting\n")
            except Exception as e:
                f.write(f"{stamp()} [capture] reconnecting ({type(e).__name__})\n")
                await asyncio.sleep(2)
            finally:
                try:
                    await c.disconnect()
                except Exception:
                    pass
        f.write(f"{stamp()} [capture] done\n")


asyncio.run(main())
