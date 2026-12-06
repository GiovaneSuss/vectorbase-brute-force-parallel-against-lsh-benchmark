// brute_force — experimento de busca exata sobre o banco em memoria compartilhada.
//
//   brute_force [--dataset auto|sift1m|sift10m|siftsmall] [--threads N | --seq] [--queries Q] [--k K] [--repeats R]
//               [--baseline SEGUNDOS] [--out results/brute-force]
//
// Precisa do banco no ar (`make up-db-1m` / `make up-db-10m`); com --dataset auto (padrao) usa o unico
// banco que estiver no ar. Para cada repeticao, busca as Q primeiras queries do dataset,
// mede tempo, CPU e energia, confere o recall@K contra o ground truth e grava os CSVs em
// <out>/<data-hora>_<seq|tN>/ (summary.csv por repeticao, threads.csv por thread, queries.csv por query) e uma
// linha agregada em <out>/runs.csv.
//
// Compilado com -DUSE_MPI (bin/brute_force_mpi, via mpicxx) vira a versao MPI: rodar com
// `mpirun -np P bin/brute_force_mpi ...`. Os P processos dividem a base como as P threads do OpenMP
// (bf_search_mpi), o rank 0 mede o tempo/energia, junta as estatisticas dos outros e grava os CSVs
// (algorithm = brute-force-mpi, threads = P processos, pasta <data-hora>_mpiP). O sequencial continua sendo o
// bin/brute_force --seq.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include <omp.h>
#include <sched.h>
#include <sys/stat.h>

#include "brute_force.h"
#ifdef USE_MPI
#include <mpi.h>

#include "brute_force_mpi.h"
#endif
#include "metrics.h"
#include "recall.h"
#include "shm_db.h"

namespace {

struct Options {
    std::string dataset = "auto"; // auto = o unico banco no ar
    bool sequential = false;
    int threads = 1;
    bool threads_set = false; // --threads informado (na versao MPI precisa bater com o numero de processos)
    int queries = 1024;
    int k = 10;
    int repeats = 5;
    double baseline_s = 0; // tempo medio do sequencial, para calcular speedup/eficiencia (0 = nao informado)
    std::string out_dir = "results/brute-force";
};

int usage() {
    std::fprintf(stderr,
                 "uso: brute_force [--dataset auto|sift1m|sift10m|siftsmall] [--threads N | --seq] [--queries Q] [--k K]\n"
                 "                 [--repeats R] [--baseline SEGUNDOS] [--out DIR]\n");
    return 2;
}

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("faltou o valor de " + a);
            return argv[++i];
        };
        if (a == "--dataset") o.dataset = next();
        else if (a == "--threads") o.threads = std::stoi(next()), o.threads_set = true;
        else if (a == "--seq") o.sequential = true;
        else if (a == "--queries") o.queries = std::stoi(next());
        else if (a == "--k") o.k = std::stoi(next());
        else if (a == "--repeats") o.repeats = std::stoi(next());
        else if (a == "--baseline") o.baseline_s = std::stod(next());
        else if (a == "--out") o.out_dir = next();
        else throw std::runtime_error("opcao desconhecida: " + a);
    }
    if (o.sequential) o.threads = 1;
    if (o.threads < 1 || o.queries < 1 || o.k < 1 || o.repeats < 1)
        throw std::runtime_error("--threads, --queries, --k e --repeats precisam ser >= 1");
    return o;
}

struct RepeatResult {
    double search_s = 0;   // tempo de parede de todas as queries (so a busca)
    double merge_s = 0;    // parte do search_s gasta no merge sequencial dos top-k locais
    double cpu_s = 0;      // CPU (user + sys) do processo inteiro durante a busca
    double energy_j = NAN; // energia do pacote da CPU (RAPL) ou NAN se indisponivel
    double start_unix = 0, end_unix = 0; // relogio de calendario, para cruzar com logs externos de potencia
    ProcessUsage usage_delta;
    std::vector<ThreadStats> threads;
};

} // namespace

int main(int argc, char** argv) {
#ifdef USE_MPI
    MPI_Init(&argc, &argv);
    int rank = 0, nprocs = 1;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &nprocs);
    const char* unit = "processos";
#else
    const int rank = 0;
    const char* unit = "threads";
#endif
    const bool root = rank == 0; // so o rank 0 imprime, mede energia e grava os CSVs

    Options opt;
    try {
        opt = parse(argc, argv);
#ifdef USE_MPI
        if (opt.sequential)
            throw std::runtime_error("a versao MPI nao tem --seq: o sequencial e o bin/brute_force --seq");
        if (opt.threads_set && opt.threads != nprocs)
            throw std::runtime_error("--threads " + std::to_string(opt.threads) + " diferente dos " +
                                     std::to_string(nprocs) + " processos do mpirun (-np)");
        opt.threads = nprocs;
#endif
    } catch (const std::exception& e) {
        int code = 2;
        if (root) {
            std::fprintf(stderr, "erro: %s\n", e.what());
            code = usage();
        }
#ifdef USE_MPI
        MPI_Finalize();
#endif
        return code;
    }

    try {
        DbView db = attach_db(resolve_dataset(opt.dataset));
        const DbHeader& h = *db.hdr;
        if (opt.queries > h.n_query)
            throw std::runtime_error("--queries " + std::to_string(opt.queries) + " maior que as " +
                                     std::to_string(h.n_query) + " queries do dataset");
        if (opt.k > h.gt_k)
            throw std::runtime_error("--k " + std::to_string(opt.k) + " maior que o ground truth (k=" +
                                     std::to_string(h.gt_k) + ")");

        const int T = opt.threads;
        const int n = h.n_base, d = h.d, k = opt.k, Q = opt.queries;
#ifdef USE_MPI
        const std::string algorithm = "brute-force-mpi";
        const std::string mode = "MPI, " + std::to_string(T) + " processos";
#else
        const std::string algorithm = opt.sequential ? "brute-force-seq" : "brute-force-par";
        const std::string mode = opt.sequential ? "sequencial" : "paralelo, " + std::to_string(T) + " threads";
#endif

        if (root)
            std::printf("[brute-force] %s | banco '%s' (%d x %d) | %d queries | k=%d | %d repeticao(oes)\n",
                        mode.c_str(), h.dataset, n, d, Q, k, opt.repeats);

        std::vector<Neighbor> results(size_t(Q) * k);
        std::vector<Neighbor> scratch(size_t(T) * k);
        std::vector<ThreadStats> warm(T);
        double warm_merge = 0;
#ifdef USE_MPI
        std::vector<Neighbor> local(k); // top-k deste processo; `scratch` faz o papel do buffer do Gather no rank 0
#endif

        // Aquecimento (fora do tempo): uma query completa carrega a base na cache/TLB e, no paralelo, cria o
        // pool de threads do OpenMP (no MPI, estabelece as conexoes entre os processos) — sem isso a primeira
        // repeticao pagaria esses custos sozinha.
#ifdef USE_MPI
        bf_search_mpi(db.base, n, d, db.queries, k, rank, T, MPI_COMM_WORLD, local, scratch, warm[0], warm_merge,
                      results.data());
#else
        if (opt.sequential) bf_search_sequential(db.base, n, d, db.queries, k, results.data());
        else bf_search_parallel(db.base, n, d, db.queries, k, T, scratch, warm.data(), warm_merge, results.data());
#endif

        EnergyMeter energy;
        const bool measure_energy = root && energy.available(); // RAPL e do pacote inteiro: so o rank 0 le
        if (root && !energy.available())
            std::printf("  energia: %s — gravando NA\n", energy.unavailable_reason().c_str());

        std::vector<RepeatResult> reps;
        for (int r = 0; r < opt.repeats; r++) {
            RepeatResult rr;
            rr.threads.assign(T, ThreadStats{});
#ifdef USE_MPI
            ThreadStats mine; // estatisticas deste processo; vao para rr.threads no rank 0 no fim da repeticao
            MPI_Barrier(MPI_COMM_WORLD); // todos comecam juntos
#endif

            ProcessUsage u0 = process_usage();
            if (measure_energy) energy.start();
            rr.start_unix = unix_time();
            const double t0 = wall_time();

            for (int q = 0; q < Q; q++) {
                const float* query = db.queries + size_t(q) * d;
                Neighbor* out = &results[size_t(q) * k];
#ifdef USE_MPI
                bf_search_mpi(db.base, n, d, query, k, rank, T, MPI_COMM_WORLD, local, scratch, mine, rr.merge_s,
                              out);
#else
                if (opt.sequential) {
                    const double w0 = wall_time(), c0 = thread_cpu_time();
                    bf_search_sequential(db.base, n, d, query, k, out);
                    rr.threads[0].scan_s += wall_time() - w0;
                    rr.threads[0].cpu_s += thread_cpu_time() - c0;
                    rr.threads[0].end = n;
                    rr.threads[0].last_cpu = sched_getcpu();
                } else {
                    bf_search_parallel(db.base, n, d, query, k, T, scratch, rr.threads.data(), rr.merge_s, out);
                }
#endif
            }

#ifdef USE_MPI
            MPI_Barrier(MPI_COMM_WORLD); // a repeticao so termina quando o ultimo processo termina
#endif
            rr.search_s = wall_time() - t0;
            rr.end_unix = unix_time();
            if (measure_energy) rr.energy_j = energy.stop_joules();
            ProcessUsage u1 = process_usage();
            rr.cpu_s = (u1.user_s - u0.user_s) + (u1.sys_s - u0.sys_s);
            rr.usage_delta.invol_ctx_switches = u1.invol_ctx_switches - u0.invol_ctx_switches;
            rr.usage_delta.vol_ctx_switches = u1.vol_ctx_switches - u0.vol_ctx_switches;
            rr.usage_delta.minor_faults = u1.minor_faults - u0.minor_faults;
            rr.usage_delta.max_rss_kb = u1.max_rss_kb;
#ifdef USE_MPI
            // No MPI cada processo tem o seu getrusage: o CPU e as trocas de contexto do "processo" passam a ser
            // a soma dos P processos (o equivalente ao processo unico com P threads do OpenMP); RSS = o maior.
            {
                double cpu_sum = 0;
                long counts[3] = {rr.usage_delta.invol_ctx_switches, rr.usage_delta.vol_ctx_switches,
                                  rr.usage_delta.minor_faults};
                long counts_sum[3] = {0, 0, 0};
                long rss_max = 0;
                MPI_Reduce(&rr.cpu_s, &cpu_sum, 1, MPI_DOUBLE, MPI_SUM, 0, MPI_COMM_WORLD);
                MPI_Reduce(counts, counts_sum, 3, MPI_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
                MPI_Reduce(&rr.usage_delta.max_rss_kb, &rss_max, 1, MPI_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                MPI_Gather(&mine, int(sizeof(ThreadStats)), MPI_BYTE, rr.threads.data(), int(sizeof(ThreadStats)),
                           MPI_BYTE, 0, MPI_COMM_WORLD);
                rr.cpu_s = cpu_sum;
                rr.usage_delta.invol_ctx_switches = counts_sum[0];
                rr.usage_delta.vol_ctx_switches = counts_sum[1];
                rr.usage_delta.minor_faults = counts_sum[2];
                rr.usage_delta.max_rss_kb = rss_max;
            }
#endif

            if (root)
                std::printf("  repeticao %d: %.3f s (%.2f ms/query, merge %.3f ms) | CPU %.2f s (%.0f%% de %d %s)%s\n",
                            r + 1, rr.search_s, rr.search_s * 1e3 / Q, rr.merge_s * 1e3, rr.cpu_s,
                            100.0 * rr.cpu_s / (rr.search_s * T), T, unit,
                            std::isnan(rr.energy_j) ? "" : (" | " + fmt(rr.energy_j, 2) + " J").c_str());
            reps.push_back(std::move(rr));
        }

#ifdef USE_MPI
        // Daqui para baixo (recall, impressao e CSVs) e so o rank 0, que tem o resultado e as estatisticas de todos.
        if (!root) {
            detach_db(db);
            MPI_Finalize();
            return 0;
        }
#endif

        // Brute-force e exato: o recall esperado e 1.0 (ver common/recall.h sobre empates de distancia).
        const std::vector<QueryRecall> per_query =
            per_query_recall(results.data(), Q, k, db.gt, h.gt_k, db.base, db.queries, d);
        Recall recall;
        for (const QueryRecall& q : per_query) {
            recall.strict += q.strict / Q;
            recall.tie_aware += q.tie_aware / Q;
        }
        const RecallSummary rsum = summarize_recall(per_query);

        // ------------------------------------------------------------------------------------------
        // Agregados, impressao e CSVs
        // ------------------------------------------------------------------------------------------
        std::vector<double> search, merge, cpu, energy_v;
        for (const auto& rr : reps) {
            search.push_back(rr.search_s);
            merge.push_back(rr.merge_s);
            cpu.push_back(rr.cpu_s);
            if (!std::isnan(rr.energy_j)) energy_v.push_back(rr.energy_j);
        }
        const double search_mean = mean(search), cpu_mean = mean(cpu);
        const double energy_mean = energy_v.empty() ? NAN : mean(energy_v);
        const double speedup = opt.baseline_s > 0 ? opt.baseline_s / search_mean : NAN;
        const double efficiency = opt.baseline_s > 0 ? speedup / T : NAN;
        const double cpu_util = cpu_mean / (search_mean * T);
        // Banda efetiva: cada query le a base inteira (n * d floats) — compara com o teto medido pelo membw.
        const double effective_gbps = double(n) * d * sizeof(float) * Q / search_mean / 1e9;

#ifdef USE_MPI
        const std::string run_id = timestamp_id() + "_mpi" + std::to_string(T);
#else
        const std::string run_id = timestamp_id() + "_" + (opt.sequential ? "seq" : "t" + std::to_string(T));
#endif
        const std::string run_dir = unique_run_dir(opt.out_dir + "/" + run_id);
        make_dirs(run_dir);

        std::printf("\n  resultado: %.3f s +- %.3f (%.2f ms/query, %.1f queries/s)\n", search_mean, stddev(search),
                    search_mean * 1e3 / Q, Q / search_mean);
        std::printf("  recall@%d = %.4f (considerando empates de distancia) | %.4f (estrito, por id)\n", k,
                    recall.tie_aware, recall.strict);
        std::printf("  banda efetiva: %.1f GB/s (base inteira lida por query)\n", effective_gbps);
        // CPU do processo inclui o tempo em que as threads do OpenMP ficam "girando" esperando a proxima regiao
        // paralela — isso tambem gasta energia, por isso e esse o numero usado como proxy de energia.
        std::printf("  CPU: %.2f s por repeticao (%.0f%% de utilizacao media de %d %s)\n", cpu_mean,
                    100 * cpu_util, T, unit);
        if (!std::isnan(energy_mean))
            std::printf("  energia: %.2f J por repeticao (%.2f W medios, %.3f mJ/query)\n", energy_mean,
                        energy_mean / search_mean, energy_mean * 1e3 / Q);
        if (!std::isnan(speedup))
            std::printf("  speedup %.2fx sobre o sequencial (%.3f s) | eficiencia %.0f%%\n", speedup, opt.baseline_s,
                        100 * efficiency);

        // Por thread (media das repeticoes). "ocupacao" = fracao do tempo total de busca em que a thread
        // estava varrendo a sua fatia; o resto ela passou esperando as outras na barreira ou o merge.
        // Ocupacoes desiguais entre threads = desbalanceamento de carga.
        std::printf("\n  %-6s %-19s %9s %9s %8s %6s\n", "thread", "faixa de vetores", "varredura", "CPU", "ocupacao",
                    "nucleo");
        CsvTable threads_csv({"run_id", "repeat", "thread", "begin", "end", "vectors", "scan_s", "cpu_s",
                              "occupancy_pct", "last_cpu"});
        for (int t = 0; t < T; t++) {
            double scan = 0, tcpu = 0;
            for (size_t r = 0; r < reps.size(); r++) {
                const ThreadStats& s = reps[r].threads[t];
                scan += s.scan_s;
                tcpu += s.cpu_s;
                threads_csv.add_row({run_id, std::to_string(r + 1), std::to_string(t), std::to_string(s.begin),
                                     std::to_string(s.end), std::to_string(s.end - s.begin), fmt(s.scan_s),
                                     fmt(s.cpu_s), fmt(100 * s.scan_s / reps[r].search_s, 1),
                                     std::to_string(s.last_cpu)});
            }
            scan /= reps.size();
            tcpu /= reps.size();
            const ThreadStats& last = reps.back().threads[t];
            std::string range = std::to_string(last.begin) + "-" + std::to_string(last.end);
            std::printf("  %-6d %-19s %8.3fs %8.3fs %7.0f%% %6d\n", t, range.c_str(), scan, tcpu,
                        100 * scan / search_mean, last.last_cpu);
        }

        CsvTable summary_csv({"run_id", "repeat", "search_s", "merge_s", "ms_per_query", "cpu_s", "cpu_util_pct",
                              "energy_j", "invol_ctx_switches", "vol_ctx_switches", "minor_faults",
                              "search_start_unix", "search_end_unix"});
        for (size_t r = 0; r < reps.size(); r++) {
            const RepeatResult& rr = reps[r];
            summary_csv.add_row({run_id, std::to_string(r + 1), fmt(rr.search_s), fmt(rr.merge_s),
                                 fmt(rr.search_s * 1e3 / Q, 4), fmt(rr.cpu_s), fmt(100 * rr.cpu_s / (rr.search_s * T), 1),
                                 fmt_or_na(rr.energy_j, 3), std::to_string(rr.usage_delta.invol_ctx_switches),
                                 std::to_string(rr.usage_delta.vol_ctx_switches),
                                 std::to_string(rr.usage_delta.minor_faults), fmt(rr.start_unix, 3),
                                 fmt(rr.end_unix, 3)});
        }

        // Por query (resultado da ultima repeticao — a busca e deterministica, todas dao o mesmo).
        CsvTable queries_csv({"run_id", "query", "recall_at_k", "recall_at_k_strict", "dist_ratio_mean",
                              "dist_ratio_kth"});
        for (int q = 0; q < Q; q++)
            queries_csv.add_row({run_id, std::to_string(q), fmt(per_query[q].tie_aware, 4),
                                 fmt(per_query[q].strict, 4), fmt_or_na(per_query[q].ratio_mean, 6),
                                 fmt_or_na(per_query[q].ratio_kth, 6)});

        CsvTable runs_csv({"run_id", "timestamp", "host", "cpu_model", "algorithm", "dataset", "threads", "n_base", "d",
                           "queries", "k", "repeats", "search_s_mean", "search_s_std", "search_s_min", "ms_per_query",
                           "queries_per_s", "merge_s_mean", "recall_at_k", "recall_at_k_strict", "cpu_s_mean", "cpu_util_pct", "energy_j_mean",
                           "avg_power_w", "energy_mj_per_query", "baseline_s", "speedup", "efficiency",
                           "max_rss_mb", "omp_proc_bind", "omp_places", "effective_gbps", "recall_min_query",
                           "queries_perfect_pct", "dist_ratio_mean", "dist_ratio_kth_max"});
        runs_csv.add_row({run_id, timestamp_iso(), hostname(), cpu_model(), algorithm, h.dataset, std::to_string(T),
                          std::to_string(n), std::to_string(d), std::to_string(Q), std::to_string(k),
                          std::to_string(opt.repeats), fmt(search_mean), fmt(stddev(search)),
                          fmt(*std::min_element(search.begin(), search.end())), fmt(search_mean * 1e3 / Q, 4),
                          fmt(Q / search_mean, 2), fmt(mean(merge)), fmt(recall.tie_aware, 4), fmt(recall.strict, 4), fmt(cpu_mean),
                          fmt(100 * cpu_util, 1), fmt_or_na(energy_mean, 3),
                          fmt_or_na(energy_mean / search_mean, 3), fmt_or_na(energy_mean * 1e3 / Q, 4),
                          opt.baseline_s > 0 ? fmt(opt.baseline_s) : "NA", fmt_or_na(speedup, 3),
                          fmt_or_na(efficiency, 3), fmt(reps.back().usage_delta.max_rss_kb / 1024.0, 1),
                          env_or("OMP_PROC_BIND", "unset"), env_or("OMP_PLACES", "unset"), fmt(effective_gbps, 2),
                          fmt(rsum.min_tie_aware, 4), fmt(rsum.perfect_pct, 2), fmt_or_na(rsum.ratio_mean, 6),
                          fmt_or_na(rsum.ratio_kth_max, 6)});

        summary_csv.write(run_dir + "/summary.csv");
        threads_csv.write(run_dir + "/threads.csv");
        queries_csv.write(run_dir + "/queries.csv");
        runs_csv.write(run_dir + "/run.csv");
        runs_csv.append(opt.out_dir + "/runs.csv");
        std::printf("\n  CSVs gravados em %s/ (e uma linha em %s/runs.csv)\n", run_dir.c_str(), opt.out_dir.c_str());

        detach_db(db);
#ifdef USE_MPI
        MPI_Finalize();
#endif
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "erro (rank %d): %s\n", rank, e.what());
#ifdef USE_MPI
        MPI_Abort(MPI_COMM_WORLD, 1); // os outros processos podem estar parados num Gather: derruba todos
#endif
        return 1;
    }
}
