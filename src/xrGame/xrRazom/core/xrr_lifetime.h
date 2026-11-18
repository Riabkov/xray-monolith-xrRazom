#pragma once

// Declared state lifetimes. A namespace-scope XrrPer<Life><State> registers itself
// at static init; the seam function that ends that lifetime resets every registered
// entry to State{} through xrr_lifetime_end. Entries of one lifetime reset in no
// stated order, so only state with no ordering constraint is declared this way.

enum class XrrLifetime : u8 { Level, Objects, World, Session };

struct XrrLifetimeEntry
{
    XrrLifetimeEntry* next;
    void (*reset)(XrrLifetimeEntry*);
};

void xrr_lifetime_register(XrrLifetime life, XrrLifetimeEntry& e);
void xrr_lifetime_end(XrrLifetime life);

template <XrrLifetime Life, class State>
class XrrScoped : XrrLifetimeEntry
{
public:
    XrrScoped() : XrrLifetimeEntry{ nullptr, &reset_entry } { xrr_lifetime_register(Life, *this); }
    XrrScoped(const XrrScoped&) = delete;
    XrrScoped& operator=(const XrrScoped&) = delete;
    State*       operator->()       { return &m_value; }
    const State* operator->() const { return &m_value; }
    State&       operator*()        { return m_value; }
private:
    static void reset_entry(XrrLifetimeEntry* e) { static_cast<XrrScoped*>(e)->m_value = State{}; }
    State m_value{};
};

template <class S> using XrrPerLevel   = XrrScoped<XrrLifetime::Level,   S>;
template <class S> using XrrPerObjects = XrrScoped<XrrLifetime::Objects, S>;
template <class S> using XrrPerWorld   = XrrScoped<XrrLifetime::World,   S>;
template <class S> using XrrPerSession = XrrScoped<XrrLifetime::Session, S>;
