#include "brute_force_mpi.h"

#include <cstddef>
#include <sched.h>

#include "distance.h"
#include "metrics.h"

// Neighbor e {float dist; int id;}: o mesmo layout do tipo pre-definido MPI_FLOAT_INT, entao o top-k vai como
// k elementos MPI_FLOAT_INT, sem tipo derivado nem serializacao.
static_assert(sizeof(Neighbor) == sizeof(float) + sizeof(int), "Neighbor precisa ter o layout de MPI_FLOAT_INT");
static_assert(offsetof(Neighbor, id) == sizeof(float), "Neighbor precisa ter o layout de MPI_FLOAT_INT");

void bf_search_mpi(const float* base, int n, int d, const float* query, int k, int rank, int size, MPI_Comm comm,
                   std::vector<Neighbor>& local, std::vector<Neighbor>& gathered, ThreadStats& stats,
                   double& merge_s, Neighbor* out) {
    // Mesma divisao por indice de vetor do OpenMP: o processo r fica com [n*r/P, n*(r+1)/P).
    const int64_t begin = int64_t(n) * rank / size;
    const int64_t end = int64_t(n) * (rank + 1) / size;

    const double w0 = wall_time();
    const double c0 = thread_cpu_time();
    TopK top(k);
    for (int64_t i = begin; i < end; i++) top.push(l2_sq(base + i * d, query, d), int(i));
    top.drain_sorted(local.data());
    stats.scan_s += wall_time() - w0;
    stats.cpu_s += thread_cpu_time() - c0;
    stats.begin = begin;
    stats.end = end;
    stats.last_cpu = sched_getcpu();

    // Reducao: o rank 0 recebe os P top-k locais (o equivalente da barreira + merge do OpenMP).
    const double m0 = wall_time();
    MPI_Gather(local.data(), k, MPI_FLOAT_INT, rank == 0 ? gathered.data() : nullptr, k, MPI_FLOAT_INT, 0, comm);
    if (rank == 0) merge_topk(gathered, size, k, out);
    merge_s += wall_time() - m0;
}
