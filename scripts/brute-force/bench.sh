#!/usr/bin/env bash
# Varredura do protocolo: roda o brute-force sequencial (baseline) e depois o paralelo para cada numero de
# threads, passando o tempo do sequencial para que cada execucao calcule speedup e eficiencia.
#
# Uso: bench.sh <binario> "<lista de threads>" [argumentos repassados ao binario...]
#
# Com MPI_BIN (e MPI_LAUNCH, ex.: "mpirun --map-by core") no ambiente, o paralelo e a versao MPI: cada valor da
# lista vira o numero de processos (`$MPI_LAUNCH -np N $MPI_BIN ...`). O sequencial continua sendo <binario> --seq.
set -euo pipefail

BIN="$1"; THREAD_LIST="$2"; shift 2

# Descobre o diretorio de saida (--out) para ler o runs.csv
OUT="results/brute-force"
args=("$@")
for ((i = 0; i < ${#args[@]}; i++)); do
    [[ "${args[i]}" == "--out" ]] && OUT="${args[i+1]}"
done

# Le a coluna $2 da ultima linha de $1 pelo nome do cabecalho
last_col() {
    awk -F, -v col="$2" 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == col) c = i; next } { v = $c } END { print v }' "$1"
}

echo "=== baseline sequencial ==="
"$BIN" --seq "$@"
BASELINE=$(last_col "$OUT/runs.csv" search_s_mean)

IDS=("$(last_col "$OUT/runs.csv" run_id)")
for t in $THREAD_LIST; do
    echo
    if [[ -n "${MPI_BIN:-}" ]]; then
        echo "=== MPI, $t processo(s) ==="
        # shellcheck disable=SC2086 # MPI_LAUNCH e o comando + opcoes, separados de proposito
        OMP_NUM_THREADS=1 ${MPI_LAUNCH:-mpirun} -np "$t" "$MPI_BIN" --baseline "$BASELINE" "$@"
    else
        echo "=== paralelo, $t thread(s) ==="
        "$BIN" --threads "$t" --baseline "$BASELINE" "$@"
    fi
    IDS+=("$(last_col "$OUT/runs.csv" run_id)")
done

echo
echo "=== resumo (baseline sequencial: ${BASELINE}s) ==="
printf "%-26s %8s %12s %10s %9s %11s %10s\n" run_id threads search_s ms/query speedup eficiencia energia_J
for id in "${IDS[@]}"; do
    awk -F, -v id="$id" '
        NR == 1 { for (i = 1; i <= NF; i++) c[$i] = i; next }
        $c["run_id"] == id {
            printf "%-26s %8s %12s %10s %9s %11s %10s\n", $c["run_id"], $c["threads"], $c["search_s_mean"],
                   $c["ms_per_query"], $c["speedup"], $c["efficiency"], $c["energy_j_mean"]
        }' "$OUT/runs.csv"
done
