# scripts/brute-force/

Busca exata (brute-force), Etapas 2 e 3 da especificação técnica. Lê a base direto do banco em memória
compartilhada (`attach_db`, ponteiros `const` — sem cópia).

- `brute_force.{h,cpp}` — as buscas:
  - `bf_search_sequential`: uma thread, sem OpenMP, varre os N vetores mantendo o top-K (baseline do speedup).
  - `bf_search_parallel`: a base é dividida em T faixas contíguas de índice de vetor (`[N*t/T, N*(t+1)/T)`);
    cada thread mantém um top-K local e, depois da barreira, um merge sequencial gera o top-K global.
- `brute_force_mpi.{h,cpp}` — `bf_search_mpi`: a mesma divisão em faixas, mas com P processos MPI. Cada
  processo lê a sua faixa direto do banco em memória compartilhada, e os top-K locais vão para o rank 0 por
  `MPI_Gather` (k pares `MPI_FLOAT_INT` por processo e por query), onde são mesclados.
- `main.cpp` — o experimento (`bin/brute_force`): aquecimento fora do tempo, R repetições sobre as Q primeiras
  queries, medições e CSVs.
  Compilado com `-DUSE_MPI` pelo `mpicxx` vira o `bin/brute_force_mpi` (`mpirun -np P bin/brute_force_mpi ...`):
  o rank 0 mede tempo e energia, soma o CPU dos P processos e grava os CSVs (pasta `<data-hora>_mpiP`,
  `algorithm = brute-force-mpi`); o `threads.csv` passa a ter uma linha por processo. O `merge_s` no MPI inclui
  a espera no `MPI_Gather`.
- `bench.sh` — varredura: sequencial + paralelo para cada número de threads, com speedup e eficiência. Com
  `MPI_BIN` no ambiente, o paralelo é o MPI (`make bench-brute-force-mpi`).

## O que é medido

Por execução (`results/brute-force/<data-hora>_<seq|tN>/`):

- `summary.csv` — por repetição: tempo de busca, tempo do merge, ms/query, CPU do processo, utilização, energia,
  trocas de contexto e horário de início/fim (`search_start_unix`/`search_end_unix`, para cruzar com o log de
  potência do HWiNFO no WSL — `scripts/energia/`).
- `threads.csv` — por thread e repetição: faixa de vetores, tempo de varredura, CPU da thread, ocupação
  (fração do tempo total em que a thread trabalhou — o resto foi espera na barreira) e núcleo usado.
- `queries.csv` — por query: recall, recall estrito e razão de distância (devolvido ÷ verdadeiro; 1,0 = exato).
- `run.csv` — uma linha agregada (média/desvio/mínimo das repetições, recall, speedup, eficiência, energia,
  `effective_gbps` — banda efetiva, base inteira lida por query, para comparar com o teto do `membw` —, pior
  recall por query, % de queries com recall 1 e razão de distância média).
  A mesma linha é acrescentada em `results/brute-force/runs.csv`, que junta todas as execuções.

Energia: lida do Intel RAPL (`/sys/class/powercap/intel-rapl:*`) quando o sistema expõe; senão fica `NA` e o
tempo de CPU serve como proxy. Não existe em WSL/VMs e pode exigir root em Linux nativo.

Recall: `recall_at_k` considera empates de distância (padrão ann-benchmarks); `recall_at_k_strict` compara
ids. Brute-force dá 1.0 no primeiro — o estrito pode dar 0.999 por empates exatos na fronteira do top-K.
