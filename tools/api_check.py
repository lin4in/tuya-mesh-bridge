"""Connect to the ESPHome node over the native API, list entities, print 15 s of device logs.
Usage: .venv/bin/python tools/api_check.py [host-or-ip]   (reads api_key from esphome/secrets.yaml)"""
import asyncio,sys,os,re,pathlib
KEY=re.search(r'^api_key:\s*"(.*)"',(pathlib.Path(__file__).parent.parent/"esphome/secrets.yaml").read_text(),re.M).group(1)
HOST=sys.argv[1] if len(sys.argv)>1 else "tuya-mesh-bridge.local"
from aioesphomeapi import APIClient, LogLevel
async def main():
    c=APIClient(HOST,6053,None,noise_psk=KEY)
    await c.connect(login=True)
    info=await c.device_info()
    print("connected:",info.name,info.esphome_version,info.mac_address,"model:",info.model)
    ents,_=await c.list_entities_services()
    print(len(ents),"entities")
    for e in ents:
        if type(e).__name__!="LightInfo": print(" ",type(e).__name__,e.name)
    print(" lights:",sum(type(e).__name__=="LightInfo" for e in ents))
    lines=[]
    def cb(m):
        lines.append(m.message.decode(errors="replace"))
    c.subscribe_logs(cb,log_level=LogLevel.LOG_LEVEL_DEBUG)
    await asyncio.sleep(15)
    import re
    for l in lines: print(re.sub(r"\x1b\[[0-9;]*m","",l)[:200])
    await c.disconnect()
asyncio.run(main())
