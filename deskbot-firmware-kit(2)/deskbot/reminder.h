#pragma once
#include <ctime>
#include <string>
#include <vector>

// Reminders that live on the board: stored in NVS, rung by the board itself.
class Reminder {
public:
    static Reminder& GetInstance() {
        static Reminder instance;
        return instance;
    }
    void Start();         // register the voice tools and start the clock
    void Check(time_t now);

private:
    struct Item {
        int id;
        std::string text;
        time_t due;    // planned time
        time_t next;   // next ring
        int rings;
        bool daily;
    };
    std::vector<Item> items_;
    std::string pending_prompt_;
    time_t pending_since_ = 0;
    int chimes_left_ = 0;

    void Load();
    void Save();
    void AddTools();
    Item* Find(int id);
    static void NextDay(Item& item, time_t now);
};
