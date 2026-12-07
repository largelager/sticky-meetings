#pragma once

#include <Arduino.h>
#include <Seeed_GFX.h>

class MeetingBrowser {
 public:
  using Request = int (*)(const char*, const String&, String&);
  using CardItem = String (*)(int&, int&);
  using RemoveItem = bool (*)(const String&);

  MeetingBrowser(Seeed_GFX &display, Request request, CardItem cardItem, RemoveItem removeItem)
      : display(display), request(request), cardItem(cardItem), removeItem(removeItem) {}

  bool active() const { return view != Home; }

  void open(bool onCard) {
    view = onCard ? Card : Library;
    index = 0;
    loadRecording();
  }

  void openTasks() {
    view = Tasks;
    allTasks = true;
    page = task = taskCount = pages = 0;
    loadNotes();
  }

  void move(int step) {
    switch (view) {
      case Library:
      case Card: {
        const int next = constrain(index + step, 0, max(0, count - 1));
        if (next != index) {
          index = next;
          loadRecording();
        }
        break;
      }
      case Actions:
        action = constrain(action + step, 0, local ? 0 : 3);
        showActions();
        break;
      case Summary:
        if (page + step >= 0 && page + step < pages) {
          page += step;
          loadNotes();
        }
        break;
      case Tasks:
        if (!taskCount) break;
        if (page + step >= 0 && page + step < pages) {
          page += step;
        } else if (task + step >= 0 && task + step < taskCount) {
          task += step;
          page = 0;
        } else {
          break;
        }
        loadNotes();
        break;
      default:
        break;
    }
  }

  void select() {
    switch (view) {
      case Library:
      case Card:
        if (id.isEmpty()) {
          loadRecording();
        } else {
          local = view == Card;
          view = Actions;
          action = 0;
          showActions();
        }
        break;
      case Actions:
        chooseAction();
        break;
      case Tasks:
        if (taskCount) {
          String reply;
          const String path = String("/api/library/") + (allTasks ? taskMeeting : id) + "/tasks/" +
                              (allTasks ? meetingTask : task) + (done ? "/open" : "/done");
          const int result = request("PUT", path, reply);
          if (result == 200) loadNotes();
          else showError(result);
        } else loadNotes();
        break;
      case Confirm:
        deleteRecording();
        break;
      default:
        break;
    }
  }

  void back() {
    switch (view) {
      case Library:
      case Card:
        view = Home;
        break;
      case Actions:
        view = local ? Card : Library;
        loadRecording();
        break;
      case Tasks:
        if (allTasks) {
          view = Home;
          allTasks = false;
          break;
        }
        [[fallthrough]];
      case Summary:
      case Confirm:
        view = Actions;
        showActions();
        break;
      default:
        break;
    }
  }

 private:
  enum View { Home, Library, Card, Actions, Summary, Tasks, Confirm };
  Seeed_GFX &display;
  Request request;
  CardItem cardItem;
  RemoveItem removeItem;
  View view = Home;
  String id, status, date, taskMeeting;
  int index = 0, count = 0, action = 0;
  int page = 0, pages = 0, task = 0, taskCount = 0;
  int meetingTask = 0;
  bool local = false, done = false, allTasks = false;

  static String field(const String &line, unsigned int &offset, char delimiter = '\t') {
    if (offset >= line.length()) return "";
    const int end = line.indexOf(delimiter, offset);
    const String value = end < 0 ? line.substring(offset) : line.substring(offset, end);
    offset = end < 0 ? line.length() : end + 1;
    return value;
  }

  static String position(int current, int total) {
    return String(current + 1) + " / " + total;
  }

  String endpoint(const char *suffix) const {
    return String("/api/library/") + id + suffix;
  }

  void render(const String &title, const String &body, const String &footer) {
    const int width = display.width(), height = display.height();
    display.fillScreen(TFT_WHITE);
    display.fillRect(0, 0, width, 76, TFT_BLACK);
    display.setTextColor(TFT_WHITE);
    display.setTextSize(3);
    display.drawString(title.c_str(), 32, 24);
    display.setTextColor(TFT_BLACK);
    display.setTextSize(2);
    unsigned int offset = 0;
    for (int row = 0; row < 8 && offset < body.length(); ++row) {
      const String line = field(body, offset, '\n');
      display.drawString(line.substring(0, 54).c_str(), 32, 104 + 38 * row);
    }
    display.drawFastHLine(32, height - 61, width - 64, TFT_BLACK);
    display.drawString(footer.substring(0, 60).c_str(), 32, height - 42);
    display.update();
  }

  void showError(int result) {
    String message = "Server request failed. Code: " + String(result);
    if (result < 0) message = "Check Wi-Fi and the Unraid connection.";
    if (result == 401) message = "Check UPLOAD_TOKEN in the card config.";
    if (result == 404) message = "Update Unraid or refresh the recording list.";
    if (result == 409) message = "Still processing. Check again later.";
    render("Could not complete request", message, "Hold AI / OK: back");
  }

  void loadRecording() {
    id = "";
    count = 0;
    if (view == Card) {
      id = cardItem(index, count);
      if (id.isEmpty()) {
        render("On microSD", "No pending or incomplete recordings.",
               "OK: refresh    Hold OK: home");
        return;
      }
      status = id.endsWith(".wav") ? "Waiting to upload" : "Incomplete recording";
      date = id;
    } else {
      String reply;
      const int result = request("GET", String("/api/library/list/") + index, reply);
      if (result != 200) {
        showError(result);
        return;
      }
      unsigned int offset = 0;
      index = field(reply, offset).toInt();
      count = field(reply, offset).toInt();
      if (!count) {
        render("Unraid recordings", "No recordings yet.", "OK: refresh    Hold OK: home");
        return;
      }
      id = field(reply, offset);
      status = field(reply, offset);
      status[0] = toupper(status[0]);
      date = field(reply, offset);
    }
    const String title = (view == Card ? "On microSD  " : "Unraid recordings  ") + position(index, count);
    render(title, date + "\n\n" + status, "Up/Down: browse    OK: actions    Hold OK: home");
  }

  void showActions() {
    const char *choices[] = {"Read summary", "View tasks", "Refresh status", "Delete recording"};
    String body = date + "\n" + status + "\n\n";
    for (int row = local ? 3 : 0; row < 4; ++row) {
      const bool selected = row == (local ? 3 : action);
      body += String(selected ? "> " : "  ") + choices[row] + "\n";
    }
    render("Recording actions", body, "Up/Down: choose    OK: select    Hold OK: back");
  }

  void chooseAction() {
    if (local || action == 3) {
      view = Confirm;
      render("Delete this recording?", date + "\n\nDeletion is permanent.",
             "OK: delete    Hold OK: cancel");
    } else if (action == 2) {
      view = Library;
      loadRecording();
    } else {
      view = action == 0 ? Summary : Tasks;
      allTasks = false;
      page = task = taskCount = pages = 0;
      loadNotes();
    }
  }

  void deleteRecording() {
    String reply;
    const int result = local ? (removeItem(id) ? 200 : 500) : request("DELETE", endpoint(""), reply);
    if (result == 200) {
      view = local ? Card : Library;
      loadRecording();
      return;
    }
    view = Actions;
    showError(result);
  }

  void loadNotes() {
    String reply;
    const String path = view == Summary ? endpoint("/summary/") + page
                      : (allTasks ? String("/api/library/tasks/") : endpoint("/tasks/")) +
                        task + "/" + page;
    const int result = request("GET", path, reply);
    if (result != 200) {
      pages = taskCount = 0;
      showError(result);
      return;
    }
    unsigned int bodyOffset = 0, headerOffset = 0;
    const String header = field(reply, bodyOffset, '\n');
    if (view == Summary) {
      page = field(header, headerOffset).toInt();
      pages = field(header, headerOffset).toInt();
      taskCount = field(header, headerOffset).toInt();
      render("Summary  " + position(page, pages), reply.substring(bodyOffset),
             "Up/Down: page    Hold OK: back");
      return;
    }
    task = field(header, headerOffset).toInt();
    taskCount = field(header, headerOffset).toInt();
    if (!taskCount) {
      render("Tasks", allTasks ? "No action items yet." : "No action items in this meeting.",
             "OK: refresh    Hold OK: back");
      return;
    }
    done = field(header, headerOffset) == "1";
    page = field(header, headerOffset).toInt();
    pages = field(header, headerOffset).toInt();
    taskMeeting = field(header, headerOffset);
    meetingTask = field(header, headerOffset).toInt();
    String title = String(done ? "Complete" : "Open") + " task  " + position(task, taskCount);
    if (pages > 1) title += "   Page " + position(page, pages);
    render(title, reply.substring(bodyOffset),
           String("Up/Down: browse    OK: ") + (done ? "reopen" : "complete") + "    Hold OK: back");
  }
};
