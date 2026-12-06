# Веса GTCRN

В прошивку входят массивы `const float` из `model/weights.c`. Они получены из `stream/onnx_models/model_trained_on_dns3.tar` на ревизии `502ebfab64da7c4a9af78dcb9c6ceef1ebb01c73`. В этой ревизии архив из каталога `stream` соответствует графу `pc_check/gtcrn_simple.onnx`. Одноимённый файл в корневом каталоге `checkpoints` содержит другую версию весов. Уведомление об авторских правах GTCRN и текст лицензии MIT приведены в [licenses/GTCRN-MIT.txt](../licenses/GTCRN-MIT.txt).

Для обычной сборки достаточно файлов в репозитории. Если нужно воспроизвести экспорт, выполните команды из корня проекта на Linux с Python 3.12 и Git. Временная директория сохранит архив и отдельное окружение Python до окончания проверки.

```sh
workdir=$(mktemp -d)
git clone https://github.com/Xiaobin-Rong/gtcrn.git "$workdir/gtcrn"
git -C "$workdir/gtcrn" checkout --detach 502ebfab64da7c4a9af78dcb9c6ceef1ebb01c73
python3 -m venv "$workdir/venv"
"$workdir/venv/bin/python" -m pip install --index-url https://download.pytorch.org/whl/cpu 'torch==2.7.1'
"$workdir/venv/bin/python" tools/weights.py \
    "$workdir/gtcrn/stream/onnx_models/model_trained_on_dns3.tar" \
    --output "$workdir/export"
cmp model/weights.c "$workdir/export/weights.c"
cmp model/weights.h "$workdir/export/weights.h"
```

Обе команды `cmp` должны завершиться с кодом 0. Скрипт сначала проверяет SHA-256 архива (`250fa2820ea9947704a62dda8e642ba773a067719c5e4294ad95aeab23f06442`), затем загружает только данные через `torch.load(weights_only=True)`. Экспортируются параметры сети и статистики нормализации. Имена и порядок индексов обучаемых тензоров соответствуют PyTorch. Для двух взаимно транспонированных матриц ERB экспортер проверяет, что каждый частотный отсчёт принадлежит максимум двум соседним полосам. Он записывает индекс первой полосы и два исходных коэффициента FP32 на отсчёт. Это удаляет нулевые коэффициенты и повторную копию банка фильтров. Счётчики обновлений BatchNorm нужны только при обучении и пропущены.
