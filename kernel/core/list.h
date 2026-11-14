// Intrusive doubly-linked list (circular, with a sentinel head).
#pragma once
#include <stddef.h>

namespace kern {}

struct ListNode {
    ListNode* prev = nullptr;
    ListNode* next = nullptr;
    bool linked() const { return next != nullptr; }
};

struct List {
    ListNode head;
    size_t count = 0;

    void init() { head.prev = head.next = &head; count = 0; }
    bool empty() const { return count == 0; }
    void push_back(ListNode* n) {
        if (!head.next) init();
        n->prev = head.prev;
        n->next = &head;
        head.prev->next = n;
        head.prev = n;
        count++;
    }
    void push_front(ListNode* n) {
        if (!head.next) init();
        n->next = head.next;
        n->prev = &head;
        head.next->prev = n;
        head.next = n;
        count++;
    }
    void insert_before(ListNode* pos, ListNode* n) {
        n->prev = pos->prev;
        n->next = pos;
        pos->prev->next = n;
        pos->prev = n;
        count++;
    }
    void remove(ListNode* n) {
        n->prev->next = n->next;
        n->next->prev = n->prev;
        n->prev = n->next = nullptr;
        count--;
    }
    ListNode* front() { return empty() ? nullptr : head.next; }
    ListNode* pop_front() {
        ListNode* n = front();
        if (n) remove(n);
        return n;
    }
    ListNode* begin() { if (!head.next) init(); return head.next; }
    ListNode* end() { return &head; }
};

#define container_of(ptr, type, member) \
    reinterpret_cast<type*>(reinterpret_cast<char*>(ptr) - offsetof(type, member))

#define list_for_each(node, list) \
    for (ListNode* node = (list).begin(), *node##_next = node->next; node != (list).end(); \
         node = node##_next, node##_next = node->next)
