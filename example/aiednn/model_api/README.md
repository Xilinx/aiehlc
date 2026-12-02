# Host-owned `main` against an exported model session

Canonical flow example: **[`../flows/5_export_session/`](../flows/5_export_session/)**.

```bash
python example/aiednn/flows/5_export_session/run.py [--model tiny]
python example/aiednn/flows/5_export_session/run.py --target vek280 --board galerina13 \
    --vitis-settings <.../Vitis/settings64.sh>
```

This directory keeps a small standalone generator for the same path (`gen.py` + `host.cc`):

```bash
PYTHONPATH=src python example/aiednn/model_api/gen.py --run
```
