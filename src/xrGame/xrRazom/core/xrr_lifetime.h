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

void xrr_lifetime_register(XrrLifetime life, XrrLifetimeEntry& entry);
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
    static void reset_entry(XrrLifetimeEntry* entry) { static_cast<XrrScoped*>(entry)->m_value = State{}; }
    State m_value{};
};

template <class State> using XrrPerLevel   = XrrScoped<XrrLifetime::Level,   State>;
template <class State> using XrrPerObjects = XrrScoped<XrrLifetime::Objects, State>;
template <class State> using XrrPerWorld   = XrrScoped<XrrLifetime::World,   State>;
template <class State> using XrrPerSession = XrrScoped<XrrLifetime::Session, State>;
