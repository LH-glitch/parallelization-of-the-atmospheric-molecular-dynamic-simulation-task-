#pragma once
#include <mpi.h>
#include <vector>

// Two-level hierarchical MPI allreduce for double arrays.
//
// Ranks are split into contiguous groups of group_size:
//   group 0: ranks 0..(G-1), group 1: ranks G..(2G-1), ...
//
// Each allreduce call does three steps:
//   A. MPI_Reduce   within group  -> group leader (rank 0 of group_comm_)
//   B. MPI_Allreduce among leaders via leader_comm_
//   C. MPI_Bcast    from leader   back to group
//
// When world_size <= 1 or group_size >= world_size the two-level path
// degenerates gracefully (leader_comm_ has one member; no-op allreduce).
//
// flat_allreduce() is provided for timing comparison and fallback.
class HierarchicalSync {
public:
    HierarchicalSync() = default;

    void init(int world_rank, int world_size, int group_size) {
        world_rank_ = world_rank;
        world_size_ = world_size;
        group_size_ = (group_size < 1) ? 1 : group_size;

        if (world_size_ <= 1) {
            group_id_    = 0;
            group_rank_  = 0;
            initialized_ = true;
            return;
        }

        group_id_   = world_rank_ / group_size_;
        group_rank_ = world_rank_ % group_size_;

        // All ranks join a group communicator.
        MPI_Comm_split(MPI_COMM_WORLD, group_id_, world_rank_, &group_comm_);

        // Only group leaders (group_rank_==0) join the inter-leader communicator.
        int leader_color = (group_rank_ == 0) ? 0 : MPI_UNDEFINED;
        MPI_Comm_split(MPI_COMM_WORLD, leader_color, world_rank_, &leader_comm_);

        initialized_ = true;
    }

    void finalize() {
        if (!initialized_) return;
        if (group_comm_  != MPI_COMM_NULL) { MPI_Comm_free(&group_comm_);  group_comm_  = MPI_COMM_NULL; }
        if (leader_comm_ != MPI_COMM_NULL) { MPI_Comm_free(&leader_comm_); leader_comm_ = MPI_COMM_NULL; }
        initialized_ = false;
    }

    // Two-level allreduce (SUM / MIN / MAX). Result written to inout on all ranks.
    void allreduce(double* inout, int count, MPI_Op op) {
        ++hier_call_count_;
        if (world_size_ <= 1) return;

        buf_.resize(static_cast<std::size_t>(count));
        double t0;

        // Step A: intra-group reduce to leader.
        t0 = MPI_Wtime();
        if (group_rank_ == 0) {
            MPI_Reduce(MPI_IN_PLACE, inout, count, MPI_DOUBLE, op, 0, group_comm_);
        } else {
            MPI_Reduce(inout, buf_.data(), count, MPI_DOUBLE, op, 0, group_comm_);
        }
        local_sync_s_ += MPI_Wtime() - t0;

        // Step B: leaders exchange globally.
        t0 = MPI_Wtime();
        if (group_rank_ == 0 && leader_comm_ != MPI_COMM_NULL) {
            MPI_Allreduce(MPI_IN_PLACE, inout, count, MPI_DOUBLE, op, leader_comm_);
        }
        leader_sync_s_ += MPI_Wtime() - t0;

        // Step C: leader broadcasts global result back to group.
        t0 = MPI_Wtime();
        MPI_Bcast(inout, count, MPI_DOUBLE, 0, group_comm_);
        bcast_sync_s_ += MPI_Wtime() - t0;
    }

    // Flat MPI_Allreduce over MPI_COMM_WORLD with timing (comparison / fallback).
    void flat_allreduce(double* inout, int count, MPI_Op op) {
        ++flat_call_count_;
        if (world_size_ <= 1) return;
        double t0 = MPI_Wtime();
        MPI_Allreduce(MPI_IN_PLACE, inout, count, MPI_DOUBLE, op, MPI_COMM_WORLD);
        flat_sync_s_ += MPI_Wtime() - t0;
    }

    // Accumulated timing.
    double local_sync_s()        const { return local_sync_s_; }
    double leader_sync_s()       const { return leader_sync_s_; }
    double bcast_sync_s()        const { return bcast_sync_s_; }
    double hier_sync_s()         const { return local_sync_s_ + leader_sync_s_ + bcast_sync_s_; }
    double flat_sync_s()         const { return flat_sync_s_; }
    long long flat_call_count()  const { return flat_call_count_; }
    long long hier_call_count()  const { return hier_call_count_; }

    // Validation flag (set externally after comparing flat vs hier results).
    bool validation_ok()             const { return validation_ok_; }
    void set_validation_ok(bool ok)        { validation_ok_ = ok; }

    // Configuration.
    bool is_initialized()  const { return initialized_; }
    bool is_leader()       const { return group_rank_ == 0; }
    int  world_rank()      const { return world_rank_; }
    int  world_size()      const { return world_size_; }
    int  group_id()        const { return group_id_; }
    int  group_size()      const { return group_size_; }
    int  num_groups()      const { return (world_size_ + group_size_ - 1) / group_size_; }

    ~HierarchicalSync() = default;

private:
    bool     initialized_   = false;
    int      world_rank_    = 0;
    int      world_size_    = 1;
    int      group_size_    = 4;
    int      group_id_      = 0;
    int      group_rank_    = 0;
    MPI_Comm group_comm_    = MPI_COMM_NULL;
    MPI_Comm leader_comm_   = MPI_COMM_NULL;

    std::vector<double> buf_;

    double local_sync_s_   = 0.0;
    double leader_sync_s_  = 0.0;
    double bcast_sync_s_   = 0.0;
    double flat_sync_s_    = 0.0;

    long long flat_call_count_ = 0;
    long long hier_call_count_ = 0;

    bool validation_ok_ = true;
};
