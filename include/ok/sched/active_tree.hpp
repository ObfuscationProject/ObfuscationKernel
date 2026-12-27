#pragma once
#include "ok/core/types.hpp"

namespace ok::sched
{
// Intrusive AVL in insertion order. A subtree minimum lets a picker skip
// all later-than-eligible entries without losing FIFO ties.
template <class Value, class Key>
class ActiveTree
{
public:
    struct Node
    {
        Value value{};
        Key key{}, minimum{};
        Node *parent{}, *left{}, *right{};
        u32 height{};
    };

    [[nodiscard]] Node* root() const
    {
        return root_;
    }

    [[nodiscard]] usize size() const
    {
        return count_;
    }

    [[nodiscard]] Node* first(Key limit) const
    {
        auto* n = root_;
        while (n)
        {
            if (n->left && n->left->minimum <= limit)
            {
                n = n->left;
            }
            else if (n->key <= limit)
            {
                return n;
            }
            else
            {
                n = n->right;
            }
        }
        return nullptr;
    }

    static Node* leftmost(Node* n)
    {
        while (n && n->left)
        {
            n = n->left;
        }
        return n;
    }

    static Node* next(Node* n)
    {
        if (n->right)
        {
            return leftmost(n->right);
        }
        while (n->parent && n->parent->right == n)
        {
            n = n->parent;
        }
        return n->parent;
    }

    void set(Node& node, Value value, Key key)
    {
        node.value = value;
        node.key = key;
        if (node.height)
        {
            for (auto* n = &node; n; n = n->parent)
            {
                refresh(n);
            }
            return;
        }
        node.minimum = key;
        node.height = 1;
        node.parent = tail_;
        if (tail_)
        {
            tail_->right = &node;
        }
        else
        {
            root_ = &node;
        }
        tail_ = &node;
        ++count_;
        balance(node.parent);
    }

    bool remove(Node& node)
    {
        if (!node.height)
        {
            return false;
        }
        auto* parent = node.parent;
        if (node.left && node.right)
        {
            auto* successor = leftmost(node.right);
            if (successor->parent == &node)
            {
                parent = successor;
            }
            else
            {
                parent = successor->parent;
                replace(successor, successor->right);
                successor->right = node.right;
                node.right->parent = successor;
            }
            replace(&node, successor);
            successor->left = node.left;
            node.left->parent = successor;
        }
        else
        {
            replace(&node, node.left ? node.left : node.right);
            if (tail_ == &node)
            {
                tail_ = node.left ? node.left : parent;
            }
        }
        node = {};
        --count_;
        balance(parent);
        return true;
    }

private:
    static u32 height(Node* n)
    {
        return n ? n->height : 0;
    }

    static void refresh(Node* n)
    {
        auto l = height(n->left), r = height(n->right);
        n->height = 1 + (l > r ? l : r);
        n->minimum = n->key;
        if (n->left && n->left->minimum < n->minimum)
        {
            n->minimum = n->left->minimum;
        }
        if (n->right && n->right->minimum < n->minimum)
        {
            n->minimum = n->right->minimum;
        }
    }

    void replace(Node* old, Node* n)
    {
        auto* p = old->parent;
        if (!p)
        {
            root_ = n;
        }
        else if (p->left == old)
        {
            p->left = n;
        }
        else
        {
            p->right = n;
        }
        if (n)
        {
            n->parent = p;
        }
    }

    template <bool Left>
    Node* rotate(Node* n)
    {
        auto*& outer = Left ? n->right : n->left;
        auto* pivot = outer;
        auto*& inner = Left ? pivot->left : pivot->right;
        replace(n, pivot);
        outer = inner;
        if (outer)
        {
            outer->parent = n;
        }
        inner = n;
        n->parent = pivot;
        refresh(n);
        refresh(pivot);
        return pivot;
    }

    void balance(Node* n)
    {
        while (n)
        {
            refresh(n);
            if (height(n->left) > height(n->right) + 1)
            {
                if (height(n->left->right) > height(n->left->left))
                {
                    rotate<true>(n->left);
                }
                n = rotate<false>(n);
            }
            else if (height(n->right) > height(n->left) + 1)
            {
                if (height(n->right->left) > height(n->right->right))
                {
                    rotate<false>(n->right);
                }
                n = rotate<true>(n);
            }
            n = n->parent;
        }
    }

    Node *root_{}, *tail_{};
    usize count_{};
};
} // namespace ok::sched
