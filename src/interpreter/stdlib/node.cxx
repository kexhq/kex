#include "../evaluator.hxx"

namespace kex::interpreter {

// The tree walker is a single process tree inside one OS process: it has no
// node name and nothing to connect to. These answers are the ones an unnamed
// BEAM node gives, so a program that checks `Node.alive?` first behaves the
// same on both backends.
auto Evaluator::registerNodeBuiltins() -> void {
    defineIntrinsic("Node.self", [](std::vector<ValuePtr>) -> ValuePtr {
        return Value::atom("nonode@nohost");
    });
    defineIntrinsic(
        "Node.alive?", [](std::vector<ValuePtr>) -> ValuePtr { return Value::boolean(false); });
    defineIntrinsic("Node.list", [](std::vector<ValuePtr>) -> ValuePtr { return Value::list({}); });
    defineIntrinsic("Node.start", [](std::vector<ValuePtr>) -> ValuePtr {
        return Value::error(
            Value::string(
                "the tree-walk interpreter cannot be a distributed node; run on the BEAM"));
    });
    defineIntrinsic(
        "Node.stop", [](std::vector<ValuePtr>) -> ValuePtr { return Value::boolean(false); });
    defineIntrinsic(
        "Node.connect", [](std::vector<ValuePtr>) -> ValuePtr { return Value::boolean(false); });
    defineIntrinsic(
        "Node.disconnect", [](std::vector<ValuePtr>) -> ValuePtr { return Value::boolean(false); });
    defineIntrinsic(
        "Node.setCookie", [](std::vector<ValuePtr>) -> ValuePtr { return Value::unit(); });
    defineIntrinsic("Node.send", [](std::vector<ValuePtr>) -> ValuePtr { return Value::unit(); });
    defineIntrinsic(
        "Node.whereIs", [](std::vector<ValuePtr>) -> ValuePtr { return Value::none(); });
    // Node.spawn(node, block): on this node, the only one, a new process that
    // runs the block. Any other node cannot be reached, and BEAM's spawn to
    // one answers a process that is already dead: so does this one.
    // Registered as Task.start is (defineDual), so starting the child does not
    // run inside node.kex's wrapper frame.
    defineDual("Node.spawn", [this](std::vector<ValuePtr> args) -> ValuePtr {
        auto* node = args.empty() ? nullptr : std::get_if<AtomValue>(&args[0]->data);
        if (node && node->name == "nonode@nohost" && args.size() >= 2) {
            return Value::process(m_scheduler->spawnBlock(args[1]), m_scheduler.get());
        }
        const auto dead = m_scheduler->spawnBlock(Value::none());
        m_scheduler->terminate(dead);
        return Value::process(dead, m_scheduler.get());
    });
}

} // namespace kex::interpreter
