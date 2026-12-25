// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/picture/CompEval.h"
#include "engine/FileStamp.h"
#include "engine/picture/CompCamera.h"
#include "engine/picture/CompTrack.h"

#include "core/CompGraph.h"
#include "core/CompTrack.h"
#include "core/Keyframes.h"
#include "core/Types.h"

#include <QDataStream>
#include <QHash>
#include <QIODevice>
#include <QSet>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <optional>

namespace Picture::Comp {

// ---- Cache ----

std::shared_ptr<const Buf> Cache::find(uint64_t key)
{
    std::lock_guard lock(m_mutex);
    const auto it = m_items.find(key);
    return it == m_items.end() ? nullptr : it->second.pic;
}

void Cache::put(uint64_t key, std::shared_ptr<const Buf> b, uint64_t tag)
{
    if (!b) return;
    const size_t n = b->px.size();
    if (n > m_max / 2) return;
    std::lock_guard lock(m_mutex);
    if (m_items.count(key)) return;
    while (m_bytes + n > m_max && !m_order.empty()) {
        const auto it = m_items.find(m_order.front());
        if (it != m_items.end()) {
            m_bytes -= it->second.pic->px.size();
            m_items.erase(it);
        }
        m_order.erase(m_order.begin());
    }
    m_items.emplace(key, Item{std::move(b), tag});
    m_order.push_back(key);
    m_bytes += n;
}

void Cache::clear()
{
    std::lock_guard lock(m_mutex);
    m_items.clear();
    m_order.clear();
    m_bytes = 0;
}

void Cache::keepOnly(const std::function<bool(uint64_t tag)>& keep)
{
    std::lock_guard lock(m_mutex);
    for (auto it = m_items.begin(); it != m_items.end();) {
        if (keep(it->second.tag)) {
            ++it;
            continue;
        }
        m_bytes -= it->second.pic->px.size();
        it = m_items.erase(it);
    }
    std::erase_if(m_order, [&](uint64_t k) { return !m_items.count(k); });
}

size_t Cache::bytes() const
{
    std::lock_guard lock(m_mutex);
    return m_bytes;
}

namespace {

uint64_t mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

// Hash of a node's own values (keys sorted: QVariantMap), its kind and the output it is made for
uint64_t ownHash(const QString& type, const QVariantMap& values, const Env& env)
{
    QByteArray bytes;
    {
        QDataStream s(&bytes, QIODevice::WriteOnly);
        s << type << values << env.size << env.scale;
    }
    return mix(qHashBits(bytes.constData(), size_t(bytes.size()), 0x51ab),
               qHashBits(bytes.constData(), size_t(bytes.size()), 0x7f31));
}

struct NodeState {
    const CompNode* node = nullptr;
    const NodeType* kind = nullptr;
    Buf own;                          // made here (pooled)
    std::shared_ptr<const Buf> kept;  // from / into the cache
    const Buf* pic = nullptr;         // the picture (own, kept or borrowed), nullptr = nothing
    int readers = 0;                  // nodes still to read it
    bool isStatic = false;
    uint64_t key = 0;
    bool needed = false;              // the output depends on it (and no cached node in between)
    bool hit = false;                 // static and found in the cache: its inputs are not evaluated
    bool fusedInto = false;           // a compound track painted straight onto the merge that reads it
    int through = -1;                 // passes this node's picture on (unknown kind, tracker): every read is its read
    int track = -1;
};

} // namespace

QStringList unknownKinds(const EffectInstance& comp)
{
    QStringList out;
    CompGraph g;
    if (!::Comp::graphOf(comp, &g)) return out;
    for (int id : g.evalOrder())
        if (const CompNode* n = g.node(id); n && !find(n->type) && !out.contains(n->type)) out << n->type;
    return out;
}

namespace {

// Nodes outside their time range taken out of g's way (activeGraph). A reader of a node that gives nothing (a
// generator, a chain of such) reads one added transparent color node instead: a filter without its src makes nothing
// at all and would end the graph. *transparent = that node's id (0 = none added). false = g unchanged
bool rangeGraph(CompGraph& g, const EffectInstance& comp, double t, double fps, const Clip* clip, int* transparent)
{
    *transparent = 0;
    // Cheap first, without allocating: a stored or animated from/until at all (most graphs have none)
    static const QLatin1String fromTail(".from"), untilTail(".until");
    bool any = false;
    for (auto it = comp.params.cbegin(); it != comp.params.cend() && !any; ++it)
        any = (it.key().endsWith(fromTail) || it.key().endsWith(untilTail)) && it.value().toDouble() != 0;
    if (clip && !any)
        for (auto it = clip->keys.cbegin(); it != clip->keys.cend() && !any; ++it) {
            if (it.value().isEmpty() || !Keys::isEffectParam(it.key())) continue;
            QString effect, full;
            any = Keys::effectParamOf(it.key(), &effect, &full) && effect == QLatin1String(::Comp::kEffectId)
                  && (full.endsWith(fromTail) || full.endsWith(untilTail));
        }
    if (!any) return false;
    const QVector<int> order = g.evalOrder();
    const double s = t / std::max(1e-6, fps);
    // The clip's own picture somewhere up the chain into id (a Clip node; not a sticker, text or image branch)
    QSet<int> seen;
    const std::function<bool(int)> fromClip = [&](int id) {
        if (id <= 0 || seen.contains(id)) return false;
        seen.insert(id);
        if (const CompNode* n = g.node(id); n && n->type == QLatin1String("clip")) return true;
        for (const CompLink& l : g.links)
            if (l.to == id && fromClip(l.from)) return true;
        return false;
    };
    QHash<int, int> through; // node out of its range -> the node whose picture it hands on (-1 = none)
    for (int id : order) {
        const CompNode* n = g.node(id);
        if (!n || !::Comp::hasRange(n->type)) continue;
        double from = 0, until = 0;
        ::Comp::rangeAt(comp, clip, id, t, &from, &until);
        if (::Comp::inRange(from, until, s)) continue;
        const CompLink* l = nullptr;
        if (n->type == QLatin1String("light_wrap")) l = g.linkInto(id, QStringLiteral("fg"));
        if (!l)
            for (const char* name : {"src", "bg", "fg"})
                if ((l = g.linkInto(id, QString::fromLatin1(name)))) break;
        int from_ = l ? l->from : -1;
        // A node that places something gives nothing outside its range, not its input unplaced over the whole frame:
        // a corner pin always, a transform of anything but the clip's own picture (a sticker, a text, an image)
        if (n->type == QLatin1String("corner_pin")) from_ = -1;
        else if (n->type == QLatin1String("transform") && from_ > 0) {
            seen.clear();
            if (!fromClip(from_)) from_ = -1;
        }
        if (from_ > 0 && through.contains(from_)) from_ = through.value(from_); // a chain (order: resolved before)
        through.insert(id, from_);
    }
    if (through.isEmpty()) return false;
    auto source = [&](int id) {
        int from = through.value(id);
        if (from < 0) {
            if (!*transparent) {
                *transparent = g.nextId();
                g.nodes << CompNode{*transparent, QStringLiteral("color"), {}};
            }
            from = *transparent;
        }
        return from;
    };
    bool changed = false;
    for (CompLink& l : g.links)
        if (through.contains(l.from)) {
            l.from = source(l.from);
            changed = true;
        }
    if (through.contains(g.out)) {
        g.out = source(g.out);
        changed = true;
    }
    return changed;
}

bool evaluateGraph(const CompGraph& g, int transparent, const EffectInstance& comp, const Env& env, Cache* cache,
                   Buf* out, Stats* stats);

constexpr const char* kTransparent = "#00000000";

} // namespace

bool evaluate(const EffectInstance& comp, const Env& env, Cache* cache, Buf* out, Stats* stats)
{
    if (env.size.isEmpty()) return false;
    CompGraph g;
    if (!::Comp::graphOf(comp, &g)) return false;
    int transparent = 0;
    rangeGraph(g, comp, env.t, env.fps, env.clip, &transparent);
    return evaluateGraph(g, transparent, comp, env, cache, out, stats);
}

bool activeGraph(const EffectInstance& comp, double t, double fps, const Clip* clip, EffectInstance* out)
{
    CompGraph g;
    int transparent = 0;
    if (!::Comp::graphOf(comp, &g) || !rangeGraph(g, comp, t, fps, clip, &transparent)) return false;
    *out = comp;
    if (transparent) out->params[CompGraph::paramKey(transparent, QStringLiteral("color"))] = QString::fromLatin1(kTransparent);
    ::Comp::setGraph(*out, g);
    return true;
}

namespace {

bool evaluateGraph(const CompGraph& g, int transparent, const EffectInstance& comp, const Env& env, Cache* cache,
                   Buf* out, Stats* stats)
{
    const QVector<int> order = g.evalOrder();
    if (order.isEmpty()) return false;

    // Values per node and which of them have keyframes
    QHash<int, QVariantMap> values;
    for (auto it = comp.params.cbegin(); it != comp.params.cend(); ++it) {
        int id = 0;
        QString key;
        if (CompGraph::splitParamKey(it.key(), &id, &key)) values[id].insert(key, it.value());
    }
    if (transparent) values[transparent].insert(QStringLiteral("color"), QString::fromLatin1(kTransparent));
    QHash<int, QSet<QString>> animated;
    if (env.clip)
        for (auto it = env.clip->keys.cbegin(); it != env.clip->keys.cend(); ++it) {
            QString effect, full, key;
            int id = 0;
            if (!it.value().isEmpty() && Keys::effectParamOf(it.key(), &effect, &full)
                && effect == QLatin1String(::Comp::kEffectId) && CompGraph::splitParamKey(full, &id, &key))
                animated[id].insert(key);
        }

    QHash<int, NodeState> state;
    state.reserve(order.size());
    for (int id : order) {
        NodeState& s = state[id];
        s.node = g.node(id);
        s.kind = s.node ? find(s.node->type) : nullptr;
    }
    // Lookups without copying a node's values (read per parameter per frame)
    static const QVariantMap kNoValues;
    auto valuesOf = [&](int id) -> const QVariantMap& {
        const auto it = values.constFind(id);
        return it == values.cend() ? kNoValues : *it;
    };
    auto isAnimated = [&](int id, const QString& key) {
        const auto it = animated.constFind(id);
        return it != animated.cend() && it->contains(key);
    };
    auto valueOf = [&](int id, const NodeType* k, const QString& key) -> double {
        if (env.clip && isAnimated(id, key))
            return Keys::valueAt(*env.clip, Keys::effectParam(::Comp::kEffectId, CompGraph::paramKey(id, key)), env.t);
        if (!k) return valuesOf(id).value(key).toDouble();
        return numValue(*k, valuesOf(id), key);
    };

    QHash<int, ::Comp::FollowTime> followTimes; // per tracker followed (gaps, lost mode) at env.t
    const int graphCamera = ::Comp::graphCamera(g); // the graph's camera (0.22)

    // Static: kind not varying, no keyframes, every connected input static; keyed by its values and the inputs' keys
    for (int id : order) {
        NodeState& s = state[id];
        if (!s.node) continue;
        bool isStatic = s.kind && !varies(*s.kind, valuesOf(id)) && !animated.contains(id);
        uint64_t key = isStatic ? ownHash(s.node->type, valuesOf(id), env) : 0;
        // A file it reads (a grade's LUT, a text's texture) keyed by its stamp too: overwritten under the same name,
        // the cache kept the old look for the renderer's life
        if (isStatic)
            for (const QString& fk : ::Comp::fileKeys(s.node->type))
                if (const QString path = valuesOf(id).value(fk).toString(); !path.isEmpty()) {
                    const FileStamp::Stamp st = FileStamp::recent(path);
                    key = mix(mix(key, uint64_t(st.size)), uint64_t(st.modified));
                }
        // A follower reads the followed node's values (numOf): static only while they are fixed, keyed by them (a new
        // analysis or another value is a new key)
        if (isStatic && s.kind->param(QStringLiteral("follow"))) {
            if (const int f = ::Comp::followId(valueOf(id, s.kind, QStringLiteral("follow"))); f > 0) {
                const CompNode* fn = g.node(f);
                const NodeType* fk = fn ? find(fn->type) : nullptr;
                if (animated.contains(f) || (fk && varies(*fk, valuesOf(f)))) isStatic = false;
                else key = mix(key, ownHash(fn ? fn->type : QString(), valuesOf(f), env));
            }
        }
        // A layer in a camera's space (0.22) reads the camera's values (and its tracker's): static only while those
        // are fixed (no keyframes, no drift), keyed by them
        if (isStatic && s.kind->param(QString::fromLatin1(::Comp::kCameraKey))
            && valueOf(id, s.kind, QString::fromLatin1(::Comp::kLayerDepthKey)) > 0) {
            if (const int c = ::Comp::cameraOf(comp, g, id, env.clip, env.t); c > 0) {
                const NodeType* ck = find(QString::fromLatin1(::Comp::kCameraType));
                if (animated.contains(c) || (ck && varies(*ck, valuesOf(c)))) isStatic = false;
                else key = mix(key, ownHash(QString::fromLatin1(::Comp::kCameraType), valuesOf(c), env));
                if (const int f = ::Comp::followId(valueOf(c, ck, QStringLiteral("follow"))); isStatic && f > 0) {
                    const CompNode* fn = g.node(f);
                    const NodeType* fk = fn ? find(fn->type) : nullptr;
                    if (animated.contains(f) || (fk && varies(*fk, valuesOf(f)))) isStatic = false;
                    else key = mix(key, ownHash(fn ? fn->type : QString(), valuesOf(f), env));
                }
            }
        }
        for (const CompLink& l : g.links)
            if (l.to == id) {
                const auto it = state.constFind(l.from);
                if (it == state.cend() || !it->isStatic) {
                    isStatic = false;
                } else {
                    key = mix(key, it->key);
                    key = mix(key, qHash(l.input));
                }
            }
        s.isStatic = isStatic;
        s.key = key;
    }
    // From the output back: a static node found in the cache needs nothing below it
    state[g.out].needed = true;
    for (auto it = order.crbegin(); it != order.crend(); ++it) {
        NodeState& s = state[*it];
        if (!s.needed) continue;
        if (s.isStatic && cache && (s.kept = cache->find(s.key))) {
            s.hit = true;
            continue;
        }
        for (const CompLink& l : g.links)
            if (l.to == *it && state.contains(l.from)) state[l.from].needed = true;
    }
    for (const CompLink& l : g.links)
        if (state.contains(l.from) && state.contains(l.to) && state[l.to].needed && !state[l.to].hit)
            ++state[l.from].readers;
    ++state[g.out].readers; // the result is read by the caller

    // Compound tracks painted straight onto the merge reading them (normal mode, full opacity, no mask): exactly the
    // timeline's way of laying a track on the ones below, no picture of the track alone
    if (env.paintTrack)
        for (int id : order) {
            NodeState& s = state[id];
            // Only a merge that is evaluated: its read is then the track's only one (readers counts no other)
            if (!s.needed || s.hit || !s.kind || s.kind->id != QLatin1String("merge") || g.linkInto(id, "mask"))
                continue;
            const CompLink* fg = g.linkInto(id, "fg");
            if (!fg || !state.contains(fg->from)) continue;
            NodeState& f = state[fg->from];
            if (!f.kind || f.kind->id != QLatin1String("clip") || f.readers != 1) continue;
            const int track = int(std::lround(valueOf(fg->from, f.kind, "track")));
            if (track < 0 || isAnimated(fg->from, QStringLiteral("track"))) continue;
            if (numValue(*s.kind, valuesOf(id), "mode") != 0 || isAnimated(id, QStringLiteral("opacity"))
                || valueOf(id, s.kind, "opacity") < 1.0)
                continue;
            f.fusedInto = true;
            f.track = track;
        }

    // ---- Time (NodeCtx::inputAt): what an input shows at another clip frame ----
    // The graph as stored (a link into a node as the user made it; g may have nodes out of their range taken out at t)
    // The comp as stored (Env::storedComp): links and time ranges at other times come from it
    const EffectInstance& storedComp = env.storedComp ? *env.storedComp : comp;
    std::optional<CompGraph> stored;
    auto storedGraph = [&]() -> const CompGraph* {
        if (!stored) {
            stored.emplace();
            if (!::Comp::graphOf(storedComp, &*stored)) stored->nodes.clear();
        }
        return stored->nodes.isEmpty() ? nullptr : &*stored;
    };
    std::optional<uint64_t> historyBase;
    // History key of node `from`'s picture at clip frame `when` (0 = no history)
    auto historyKey = [&](int from, double when) -> uint64_t {
        if (!env.history || !env.historyKey) return 0;
        if (!historyBase) historyBase = env.historyKey();
        if (!*historyBase) return 0;
        uint64_t k = mix(*historyBase, uint64_t(uint32_t(from)));
        k = mix(k, (uint64_t(uint32_t(env.size.width())) << 32) | uint32_t(env.size.height()));
        k = mix(k, std::bit_cast<uint64_t>(env.scale));
        return mix(k, uint64_t(std::llround(when * 1000.0)));
    };
    auto mayKeep = [&] { return !env.exact || env.exact(); };
    auto historyTag = [&] { return env.historyTag ? env.historyTag() : uint64_t(0); };
    auto pastOf = [&](int id, const QString& name, double when) -> std::shared_ptr<const Buf> {
        if (!std::isfinite(when) || when < -1e-6) return nullptr;                       // before the clip's start
        // After its end - unless the clip itself is shown past it now (the second half of a dissolve, from its handle)
        if (env.clip && when > std::max(double(env.clip->length() - 1), env.t) + 1e-6) return nullptr;
        if (std::abs(when - env.t) < 1e-9) { // now: a copy of the input as it is (owned: the caller may keep it)
            const CompLink* l = g.linkInto(id, name);
            const auto it = l ? state.constFind(l->from) : state.cend();
            if (it == state.cend() || !it->pic) return nullptr;
            return std::make_shared<const Buf>(*it->pic);
        }
        if (env.depth >= Env::kMaxTimeDepth) return nullptr;
        const CompGraph* og = storedGraph();
        const CompLink* l = og ? og->linkInto(id, name) : nullptr;
        if (!l) return nullptr;
        const int from = l->from;
        const uint64_t hk = historyKey(from, when);
        if (hk)
            if (auto hit = env.history->find(hk)) return hit;
        CompGraph part = *og;
        part.out = from;
        int none = 0;
        rangeGraph(part, storedComp, when, env.fps, env.clip, &none);
        Env sub = env;
        sub.t = when;
        sub.frameNo = env.frameNo + int64_t(std::floor(when + 1e-6)) - int64_t(std::floor(env.t + 1e-6));
        sub.depth = env.depth + 1;
        sub.paintTrack = {}; // a compound clip's tracks only now (its clipPictureAt gives nothing)
        Buf then;
        bool asked = false, have = false;
        sub.clipPicture = [&]() -> const Buf* {
            if (!asked) {
                asked = true;
                have = env.clipPictureAt && env.clipPictureAt(when, &then) && then.kind == Buf::Rgba
                       && then.w == env.size.width() && then.h == env.size.height()
                       && then.px.size() == size_t(then.w) * then.h * 4;
            }
            return have ? &then : nullptr;
        };
        Buf result;
        const bool ok = evaluateGraph(part, none, storedComp, sub, cache, &result, nullptr);
        if (!then.px.empty() && env.giveBytes) env.giveBytes(std::move(then.px));
        if (!ok) {
            if (!result.px.empty() && env.giveBytes) env.giveBytes(std::move(result.px));
            return nullptr;
        }
        auto made = std::make_shared<const Buf>(std::move(result));
        if (hk && mayKeep()) env.history->put(hk, made, historyTag());
        return made;
    };
    // A node reading an input at other times: that input's picture now kept for the next frames
    auto keepNow = [&](int id, const QString& name) {
        if (!env.history || !mayKeep()) return;
        const CompGraph* og = storedGraph();
        const CompLink* stl = og ? og->linkInto(id, name) : nullptr;
        const CompLink* l = g.linkInto(id, name);
        if (!stl || !l) return;
        const auto it = state.constFind(l->from);
        if (it == state.cend() || !it->pic || it->pic->kind != Buf::Rgba) return;
        const uint64_t hk = historyKey(stl->from, env.t);
        if (!hk || env.history->find(hk)) return;
        env.history->put(hk, std::make_shared<const Buf>(*it->pic), historyTag());
    };

    int alive = 0, peak = 0;
    auto take = [&](Buf::Kind kind) {
        Buf b;
        b.kind = kind;
        b.w = env.size.width();
        b.h = env.size.height();
        const size_t n = size_t(b.w) * b.h * Buf::channels(kind);
        b.px = env.takeBytes ? env.takeBytes(n) : std::vector<uint8_t>(n, 0);
        if (b.px.size() != n) b.px.assign(n, 0);
        peak = std::max(peak, ++alive);
        return b;
    };
    auto release = [&](NodeState& s) {
        if (!s.own.px.empty()) {
            if (env.giveBytes) env.giveBytes(std::move(s.own.px));
            s.own.px = {};
            --alive;
        }
        s.kept.reset();
        s.pic = nullptr;
    };
    auto inputOf = [&](int id, const QString& name) -> const Buf* {
        const CompLink* l = g.linkInto(id, name);
        if (!l) return nullptr;
        const auto it = state.constFind(l->from);
        return it == state.cend() ? nullptr : it->pic;
    };
    // The compound track painted straight onto merge id (no copy of a NodeState)
    auto fusedFg = [&](int id) -> const NodeState* {
        const CompLink* l = g.linkInto(id, "fg");
        if (!l) return nullptr;
        const auto it = state.constFind(l->from);
        return it != state.cend() && it->fusedInto ? &*it : nullptr;
    };
    // A node whose picture is its input's: no copy; the node owning the picture stays alive for this one's readers
    auto passOn = [&](NodeState& s, const CompLink* l) {
        if (!l) return;
        const auto it = state.find(l->from);
        if (it == state.end() || !it->pic) return;
        s.pic = it->pic;
        s.through = it->through >= 0 ? it->through : l->from;
        state[s.through].readers += s.readers;
    };
    std::function<void(int)> drop = [&](int id) { // one read of node id done
        NodeState& from = state[id];
        if (--from.readers == 0) release(from);
        if (from.through >= 0) drop(from.through);
    };

    for (int id : order) {
        if (env.cancel && env.cancel->load(std::memory_order_relaxed)) {
            for (NodeState& s : state) release(s);
            return false;
        }
        NodeState& s = state[id];
        const CompNode* n = s.node;
        if (!n || !s.needed) continue;
        const bool isStatic = s.isStatic;
        const uint64_t key = s.key;

        if (s.hit) {
            s.pic = s.kept.get();
            if (stats) ++stats->cached;
            continue; // read nothing
        } else if (s.fusedInto) {
            // made by the merge reading it
        } else if (s.kind && !s.kind->passThrough.isEmpty()) {
            passOn(s, g.linkInto(id, s.kind->passThrough));
        } else if (!s.kind) {
            // Unknown kind (newer version): its first connected input passed through
            if (stats) {
                ++stats->unknown;
                stats->unknownKinds.insert(n->type);
            }
            const CompLink* through = nullptr;
            for (const char* name : {"src", "bg", "fg"})
                if ((through = g.linkInto(id, name))) break;
            if (!through)
                for (const CompLink& l : g.links)
                    if (l.to == id) {
                        through = &l;
                        break;
                    }
            passOn(s, through);
        } else if (s.kind->id == QLatin1String("clip") && env.clipPicture) {
            const int track = int(std::lround(valueOf(id, s.kind, "track")));
            if (track < 0 || !env.paintTrack) {
                s.pic = env.clipPicture(); // borrowed, no copy
            } else {
                s.own = take(Buf::Rgba);
                if (env.paintTrack(track, s.own)) s.pic = &s.own;
                if (stats) ++stats->evaluated;
            }
        } else if (const NodeState* fused = s.kind->id == QLatin1String("merge") ? fusedFg(id) : nullptr) {
            const NodeState& f = *fused;
            const Buf* bg = inputOf(id, "bg");
            s.own = take(Buf::Rgba);
            if (bg && bg->kind == Buf::Rgba && bg->px.size() == s.own.px.size())
                std::memcpy(s.own.data(), bg->data(), bg->px.size());
            env.paintTrack(f.track, s.own);
            s.pic = &s.own;
            if (stats) ++stats->evaluated;
        } else if (s.kind->eval) {
            NodeCtx ctx;
            ctx.node = id;
            ctx.t = env.t;
            ctx.frameNo = env.frameNo;
            ctx.size = env.size;
            ctx.scale = env.scale;
            ctx.fps = env.fps;
            ctx.cancel = env.cancel;
            const NodeType* k = s.kind;
            const QVariantMap& own = valuesOf(id);
            ctx.num = [&, id, k](const QString& key) { return valueOf(id, k, key); };
            ctx.color = [&, id, k](const QString& key) {
                if (env.clip && isAnimated(id, key)) return Keys::toColor(valueOf(id, k, key));
                return colorValue(*k, own, key);
            };
            ctx.text = [&own, k](const QString& key) { return textValue(*k, own, key); };
            ctx.numOf = [&](int other, const QString& key) {
                const CompNode* o = g.node(other);
                const NodeType* ok = o ? find(o->type) : nullptr;
                // A tracker's x/y/rx/ry by the follow rule (core/CompTrack.h): not analyzed yet = at its reference
                // point, so a follower does not move (Picture::Comp::trackerValue)
                if (ok && o->type == QLatin1String(::Comp::kTrackerType)) {
                    // Losing the point (0.22): its gaps and lost mode (seen, held values)
                    auto ft = followTimes.constFind(other); // once per tracker and frame (numOf runs ~7x a follower)
                    if (ft == followTimes.cend())
                        ft = followTimes.insert(other, followTime(env.clip, other, valuesOf(other), env.t, env.fps));
                    return ::Comp::followValue(
                        key, textValue(*ok, valuesOf(other), QStringLiteral("mode")),
                        [&](const QString& q) { return valuesOf(other).contains(q) || isAnimated(other, q); },
                        [&](const QString& q) { return valueOf(other, ok, q); }, &*ft);
                }
                return valueOf(other, ok, key);
            };
            ctx.graphCamera = graphCamera;
            ctx.typeOf = [&](int other) {
                const CompNode* o = g.node(other);
                return o ? o->type : QString();
            };
            ctx.input = [&, id](const QString& name) { return inputOf(id, name); };
            ctx.take = take;
            ctx.give = [&](Buf&& b) {
                if (b.px.empty()) return;
                if (env.giveBytes) env.giveBytes(std::move(b.px));
                b.px = {};
                --alive;
            };
            ctx.clipPicture = env.clipPicture;
            ctx.mediaPicture = env.mediaPicture;
            if (!k->pastInput.isEmpty())
                ctx.inputAt = [&, id](const QString& name, double when) { return pastOf(id, name, when); };
            Buf result;
            const bool made = k->eval(ctx, &result);
            if (made && !k->pastInput.isEmpty()) keepNow(id, k->pastInput);
            // A layer in a camera's space moved by it (0.22; the transform does it in its own draw)
            if (made && !result.isNull() && finishesWithCamera(*k)) applyCamera(ctx, result);
            if (made && !result.isNull() && result.w == env.size.width()
                && result.h == env.size.height()) {
                if (isStatic && cache) {
                    s.kept = std::make_shared<const Buf>(std::move(result));
                    cache->put(key, s.kept);
                    s.pic = s.kept.get();
                    --alive; // kept by the cache now, not the pool
                } else {
                    s.own = std::move(result);
                    s.pic = &s.own;
                }
            } else if (!result.px.empty()) {
                if (env.giveBytes) env.giveBytes(std::move(result.px));
                --alive;
            }
            if (stats) ++stats->evaluated;
        }
        // Inputs read for the last time go back to the pool
        for (const CompLink& l : g.links)
            if (l.to == id && state.contains(l.from)) drop(l.from);
    }
    if (stats) stats->peakBuffers = std::max(stats->peakBuffers, peak);

    NodeState& res = state[g.out];
    const bool ok = res.pic && res.pic->kind == Buf::Rgba && res.pic->w == env.size.width()
                    && res.pic->h == env.size.height();
    if (ok) {
        if (res.pic == &res.own) {
            *out = std::move(res.own);
            res.own.px = {};
            --alive;
        } else {
            *out = take(Buf::Rgba);
            std::memcpy(out->data(), res.pic->data(), res.pic->px.size());
            out->area = res.pic->area;
            --alive;
        }
    }
    for (NodeState& s : state) release(s);
    return ok;
}

} // namespace

} // namespace Picture::Comp
