#pragma once

// Locks on the object trees of working sets, for the threads other than the
// CAN thread.
//
// The VT server adds, replaces and removes the objects of a working set only
// on the CAN thread, in update() and in join_parsing_thread(), and it holds
// the working set's object tree lock (lock_object_tree()) while it does. The
// CAN thread reads the trees without a lock. Every other thread holds the lock
// while it reads a tree: the vt_scene render task for the whole frame, the
// touch task and the AUX catalog for each lookup.
//
// Lock order (CLAUDE.md): working_set_list_mutex, then object tree locks,
// then the other locks of espVT (scene_mutex, render_request_mutex,
// touch_mutex, canvas_mutex, catalog_mutex, ...).
// - Nothing waits for working_set_list_mutex while it holds an object tree
//   lock: the CAN thread holds that mutex when update() deletes a pool.
// - Only the render task holds an object tree lock while it takes other
//   locks, a further object tree lock included. Any other thread holds one
//   object tree lock at a time, only to look up objects, and takes no other
//   lock meanwhile, so the render task can't wait on it for long.
// - Only the render task takes an object tree lock while it holds another
//   lock of espVT.

#include "isobus/isobus/isobus_virtual_terminal_server_managed_working_set.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace object_tree_lock
{
using WorkingSet = isobus::VirtualTerminalServerManagedWorkingSet;

// Holds the object tree locks of the working sets added to it, until it is
// destroyed. A tree that a Guard of this thread already holds is not locked
// again, so code that runs inside a frame can take a Guard of its own.
class Guard
{
public:
    Guard() :
      outer(innermost())
    {
        innermost() = this;
    }

    explicit Guard(const std::shared_ptr<WorkingSet> &working_set) :
      Guard()
    {
        add(working_set);
    }

    Guard(const Guard &) = delete;
    Guard &operator=(const Guard &) = delete;

    ~Guard()
    {
        // Guards end in the reverse order they were made in, on their thread
        innermost() = outer;
        while (!locks.empty())
        {
            locks.pop_back();
        }
    }

    void add(const std::shared_ptr<WorkingSet> &working_set)
    {
        if (working_set && !is_held(working_set.get()))
        {
            locks.emplace_back(working_set, working_set->lock_object_tree());
        }
    }

    template <typename Range>
    void add_all(const Range &working_sets)
    {
        for (const auto &working_set : working_sets)
        {
            add(working_set);
        }
    }

    // Whether a Guard of the calling thread holds this working set's tree
    static bool is_held(const WorkingSet *working_set)
    {
        for (const Guard *guard = innermost(); guard != nullptr; guard = guard->outer)
        {
            for (const auto &lock : guard->locks)
            {
                if (lock.first.get() == working_set)
                {
                    return true;
                }
            }
        }
        return false;
    }

private:
    // Plain pointer, so the thread-local storage needs no destructor
    static Guard *&innermost()
    {
        static thread_local Guard *guard = nullptr;
        return guard;
    }

    Guard *const outer;
    // The working set is kept alive while its mutex is locked
    std::vector<std::pair<std::shared_ptr<WorkingSet>, std::unique_lock<std::mutex>>> locks;
};

// Looks up an object under the working set's object tree lock. The object
// stays valid after that; its attributes can still change in update().
inline std::shared_ptr<isobus::VTObject> find(const std::shared_ptr<WorkingSet> &working_set, std::uint16_t object_id)
{
    if (!working_set)
    {
        return nullptr;
    }
    const Guard guard(working_set);
    return working_set->get_object_by_id(object_id);
}

// The Working Set object, looked up under the object tree lock
inline std::shared_ptr<isobus::VTObject> working_set_object(const std::shared_ptr<WorkingSet> &working_set)
{
    if (!working_set)
    {
        return nullptr;
    }
    const Guard guard(working_set);
    return working_set->get_working_set_object();
}
}
