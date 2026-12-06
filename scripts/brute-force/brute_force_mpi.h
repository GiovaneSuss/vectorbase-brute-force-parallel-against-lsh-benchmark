#pragma once

// Busca exata (brute-force) paralela com MPI: mesma divisao da versao OpenMP, mas com P processos no lugar de
// P threads. Cada processo se pluga no mesmo banco em memoria compartilhada (attach_db) e varre so a sua faixa
// contigua de vetores [n*r/P, n*(r+1)/P); os top-k locais sao reunidos no rank 0 (MPI_Gather) e mesclados la.
//
// Diferenca para o OpenMP: nao ha memoria compartilhada entre os processos para os resultados, entao o top-k de
// cada um viaja como mensagem (k pares {distancia, id} por query e por processo). A base nao e copiada: o
// segmento do banco ja e compartilhado pelo SO, e cada processo le direto dele.

#include <vector>

#include <mpi.h>

#include "brute_force.h"

// Busca uma query. `local` tem k posicoes (top-k deste processo); `gathered` so e usado no rank 0 e tem
// size * k posicoes. `stats` sao as estatisticas deste processo; `merge_s` acumula o tempo de Gather + merge
// (no rank 0; nos demais, so o envio). O resultado final (k vizinhos em ordem crescente) so e escrito em `out`
// no rank 0.
void bf_search_mpi(const float* base, int n, int d, const float* query, int k, int rank, int size, MPI_Comm comm,
                   std::vector<Neighbor>& local, std::vector<Neighbor>& gathered, ThreadStats& stats,
                   double& merge_s, Neighbor* out);
