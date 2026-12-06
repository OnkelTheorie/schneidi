#pragma once

#include <QVector>

// Back/forward history of a place in a panel (a bin, a folder), like a browser's: visit() before switching to a new
// place remembers the old one and drops the forward list; back()/forward() hand over the place to go to and put the
// current one onto the other list. The panel goes there itself (with `navigating` set, so it does not visit() again)
template <class T>
class NavHistory
{
public:
    static constexpr int kMax = 50;

    void visit(const T& from, const T& to)
    {
        if (navigating || from == to) return;
        m_back.append(from);
        if (m_back.size() > kMax) m_back.removeFirst();
        m_forward.clear();
    }
    bool canBack() const { return !m_back.isEmpty(); }
    bool canForward() const { return !m_forward.isEmpty(); }
    // The place to go to (false = none left); places `valid` refuses (removed meanwhile) are skipped and dropped
    template <class Valid>
    bool back(const T& current, T* to, Valid valid)
    {
        return step(m_back, m_forward, current, to, valid);
    }
    template <class Valid>
    bool forward(const T& current, T* to, Valid valid)
    {
        return step(m_forward, m_back, current, to, valid);
    }
    void clear()
    {
        m_back.clear();
        m_forward.clear();
    }

    bool navigating = false; // set while the panel goes to a place from back()/forward()

private:
    QVector<T> m_back, m_forward;

    template <class Valid>
    static bool step(QVector<T>& from, QVector<T>& other, const T& current, T* to, Valid valid)
    {
        while (!from.isEmpty()) {
            T place = from.takeLast();
            if (!valid(place) || place == current) continue;
            other.append(current);
            *to = place;
            return true;
        }
        return false;
    }
};
