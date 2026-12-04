# Integração P6 ↔ S4 (replay entre nuvens)

O P6 (TRA-2) é a fonte de replay; o S4 (MOD-2) é a evidência de mídia. Como os
dois rodam em VMs GCP diferentes, o vídeo **não** trafega pelo Kafka: o Kafka
leva só sessão/estado e o MP4 do cenário é compartilhado por um bucket GCS
montado no S4 com `gcsfuse`.

## Tópicos

| Direção | Tópico | Papel |
|---|---|---|
| P6 → S4 | `ods.session.started` | anuncia a sessão (`session_id`, `recording_id`, `reason`) e zera o buffer |
| P6 → S4 | `ods.p6.replay.state` | `PLAYING/PAUSED/STOPPED`, `position_ms`, `speed_factor`, `loop` |
| B4 → P6 | `ods.p6.replay.command` | START/PAUSE/RESUME/SEEK/SPEED/LOOP/STOP |
| B4 → S4 | `ods.s2.event` | dispara a extração do clipe |
| S4 → B4 | `ods.s4.clip` | descritor do clipe (mesmo `session_id` do P6) |

## Layout do bucket

O P6 sobe cada cenário como `gs://<bucket>/<recording_id>.mp4`. O S4 resolve
`<recording_id>` para `<ODS_S4_REPLAY_DIR>/<recording_id>.mp4` e copia para o
cache local no primeiro uso (seek rápido).

## Subida

P6 (VM de origem):

```bash
export KAFKA_BOOTSTRAP_SERVERS=34.66.235.91:9093
export P6_GCS_BUCKET=ods-p6-recordings
python3 -u scripts/p6_listener.py
```

S4 (VM de borda). No host:

```bash
gcsfuse --implicit-dirs ods-p6-recordings /mnt/recordings
```

No compose (`ODS_S4_P6_REPLAY=1`):

```bash
ODS_S4_KAFKA_BROKERS=34.66.235.91:9093 \
ODS_S4_P6_REPLAY=1 \
ODS_S4_REPLAY_HOST_DIR=/mnt/recordings \
docker compose up -d
```

Ou direto no binário:

```bash
./s4_media_evidence --p6-replay \
  --replay-dir /recordings --replay-cache-dir /data/recordings \
  --port 18084 --db /data/s4.db --media-dir /data/media
```

## Fluxo

1. B4 envia `ods.p6.replay.command START rec-epi-01`.
2. O P6 garante `rec-epi-01.mp4` no bucket.
3. O P6 publica `ods.session.started` e `ods.p6.replay.state`.
4. O S4 troca a fonte para o MP4, zera o buffer e toca o vídeo.
5. Um `ods.s2.event` durante o replay dispara a extração.
6. O S4 grava o clipe no NVMe e publica `ods.s4.clip`.

SEEK/PAUSE/RESUME/SPEED/LOOP/STOP são refletidos pelo estado publicado na hora
pelo P6 e aplicados pela `P6ReplayFrameSource`.

## IAM

- Service account do P6: `roles/storage.objectAdmin` no bucket.
- Service account/VM do S4: `roles/storage.objectViewer` no bucket.
