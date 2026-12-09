# Integração P6 ↔ S4 (replay entre nuvens)

O P6 (TRA-2) é a fonte de replay; o S4 (MOD-2) é a evidência de mídia. Como os
dois rodam em VMs GCP diferentes, o vídeo **não** trafega pelo Kafka: o Kafka
leva só sessão/estado do replay.

Há dois modos. O recomendado é o **`--p6-http-url`**, em que o S4 pede o
recorte de cada clipe à API HTTP do P6. O modo **`--p6-replay`** (bucket GCS +
`gcsfuse`, mais abaixo) continua disponível, mas depende de o P6 subir os
arquivos para o bucket, e no commit `921cc84` do P6 esse upload não acontece:
`scripts/p6_listener.py` importa `subir_gravacao_gcs`, que não existe em
`p6_gcs.py` (a função lá é `garantir_no_gcs`), e o `ImportError` desliga o upload
em silêncio.

## Modo `--p6-http-url` (recomendado)

O S4 trata o replay do P6 como se fosse vídeo ao vivo: o segundo 0 do arquivo
corresponde ao instante em que o replay começou, e o P6 publica no Kafka, a
cada ~1 s e a cada mudança, em que posição do arquivo está. Quando chega um
pedido de clipe com horário (`ods.s4.capture.command`, `ods.s2.event` ou
`POST /api/v1/events`), o S4:

1. converte a janela de parede em `recording_id` + `[start_ms, end_ms]`, usando
   as posições publicadas pelo P6 (`P6ReplayTimeline`);
2. pede o trecho em `GET <url-do-p6>/recordings/<recording_id>/stream?start_ms=&end_ms=`
   (`HttpP6RecordingClient`);
3. grava o MP4 recebido como qualquer clipe: hash, banco, `/api/v1/clips/<id>/media`
   e `ods.s4.clip` com o `session_id` do P6.

Os handlers, a API e o caso de uso não mudam: `P6HttpCaptureSource` ocupa o
lugar do ring buffer (porta `ICaptureBufferReader`) no relógio de parede.

```bash
./s4_media_evidence --p6-http-url http://<ip-do-p6>:8080 --camera cam-epi \
  --port 18084 --db /data/s4.db --media-dir /data/media
# ou ODS_S4_P6_HTTP_URL=http://<ip-do-p6>:8080 no compose
```

O modo exige o Kafka (sem ele o S4 não sabe o que o P6 está tocando) e não usa
ring buffer nem GStreamer na captura.

### Comportamento

| Situação | Resposta do S4 |
|---|---|
| Replay tocando, janela coberta | clipe com o trecho do arquivo |
| Replay pausado | clipe de 1 s a partir do quadro parado |
| Janela que atravessa o fim do vídeo (LOOP) | clipe da passagem que mais cobre a janela, cortado no limite dela |
| Pós-evento ainda não tocado | espera o replay chegar ao fim da janela (até o limite de espera do pedido) |
| Nenhum replay cobre a janela | `OUT_OF_BUFFER` (HTTP 422) |
| Pedido com `source_id` (evento do S2, comando ou `POST` com `source_id`) | só o replay **dessa câmera** serve; se no horário pedido o P6 tocava outro cenário, `OUT_OF_BUFFER` em vez do vídeo de outra equipe |
| Pedido com `session_id` de um replay do P6 | só aquela passagem do replay |
| Pedido sem `source_id` | o replay que mais cobre a janela; o clipe sai rotulado com a câmera desse replay |
| P6 fora do ar, HTTP de erro ou resposta que não é MP4 | `OUT_OF_BUFFER` com o motivo no barramento; HTTP 503 na API |

O S4 usa a velocidade **medida** entre os estados (o P6 toca ~7% abaixo do
tempo real) e descarta um estado cuja posição salta dentro da mesma sessão
(no SEEK, o P6 chega a publicar o `session_id` novo com a posição antiga).

### O que o P6 precisa garantir

- Arquivos com quadro-chave a cada 1 s (`-g <fps> -keyint_min <fps> -sc_threshold 0`):
  o recorte com `-c copy` começa no quadro-chave anterior. Com o `epi.mp4`
  original (quadro-chave a cada 8–10 s), um pedido de 20–25 s devolve 9,1 s
  começando em ~16 s; com o arquivo recodificado, 5,0 s exatos.
- Cada `recording_id` apontando para o arquivo certo, com erro em vez do
  `epi.mp4` como substituto quando o arquivo não existe.
- `ods.p6.replay.state` a cada ~1 s e a cada mudança, com `recording_id`,
  `state`, `position_ms`, `duration_ms`, `speed_factor` e o `session_id` e o
  `captured_at` no envelope (já é assim).
- A porta 8080 publicada no container e liberada no firewall só para a VM do S4.

### Recorte direto de uma gravação (reconstruir evidências)

Para refazer a evidência de uma ocorrência antiga sem rodar o pipeline de novo
(ex.: testes do A3 em que o S4 não tinha o vídeo do VER6), o
`ods.s4.capture.command` aceita, no modo `--p6-http-url`, três campos
opcionais. Com eles o trecho sai **direto do arquivo da gravação**, sem replay
tocando:

```json
"payload": {
  "event_id": "9a976c86-3662-5ea9-af00-f529d5676dc2",
  "source_id": "VER6",
  "media_type": "CLIP",
  "recording_id": "rec-ver6-01",
  "recording_start_ms": 12000,
  "recording_end_ms": 22000,
  "start_at": "2026-12-04T13:27:39.000Z",
  "end_at": "2026-12-04T13:27:49.000Z"
}
```

| Campo | Significado |
|---|---|
| `recording_id` | gravação do P6 (`GET /recordings`) |
| `recording_start_ms`, `recording_end_ms` | trecho **dentro do arquivo**, em ms desde o início do vídeo |
| `start_at`, `end_at` | instante **original** que o trecho mostra; vai para o descritor (`start_at`/`end_at` do clipe) |
| `event_id` | evento a que o clipe novo fica ligado (o clipe antigo continua; a consulta devolve os dois) |
| `source_id` | câmera esperada; precisa ser a da gravação (sem diferença de maiúsculas) |

O S4 consulta `GET /recordings/<id>` no P6 antes de cortar:

| Situação | Resposta |
|---|---|
| Tudo certo | `OK` + `clip_id` na hora; depois `ods.s4.clip` (rótulo = câmera registrada no P6) |
| Gravação de outra câmera ou inexistente | `ERROR SOURCE_NOT_FOUND` (resposta única) |
| S4 fora do modo `--p6-http-url` | `ERROR SOURCE_NOT_FOUND` |
| `recording_start_ms` além da duração | `ERROR OUT_OF_BUFFER` |
| `recording_end_ms` além da duração | corta no fim do arquivo e encurta `end_at` o mesmo tanto |
| Trecho maior que 300 s, campos ausentes, `start_at ≥ end_at`, `SNAPSHOT` | `ERROR OUT_OF_BUFFER` com o motivo |
| P6 aceita a gravação mas o recorte falha | `OK`, depois um segundo reply `ERROR OUT_OF_BUFFER` com o motivo |

A sincronização (que trecho do arquivo corresponde a cada ocorrência) é de quem
pede: com o instante em que a reprodução original começou (T0), a posição de
uma ocorrência é `(started_at − T0) mod duração`. Sem `recording_id`, o
comando funciona como antes.

## Tópicos (os dois modos)

| Direção | Tópico | Papel |
|---|---|---|
| P6 → S4 | `ods.session.started` | anuncia a sessão (`session_id`, `recording_id`, `reason`) e zera o buffer |
| P6 → S4 | `ods.p6.replay.state` | `PLAYING/PAUSED/STOPPED`, `position_ms`, `speed_factor`, `loop` |
| B4 → P6 | `ods.p6.replay.command` | START/PAUSE/RESUME/SEEK/SPEED/LOOP/STOP |
| B4 → S4 | `ods.s2.event` | dispara a extração do clipe |
| S4 → B4 | `ods.s4.clip` | descritor do clipe (mesmo `session_id` do P6) |

## Modo `--p6-replay` (bucket GCS)

### Layout do bucket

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
