# 35-actors: message-passing actors

Each actor is a task that owns its state and is reached only through its mailbox, a channel of a payload enum. Requests that need an answer carry a reply channel inside the message. A chat room actor fans messages out to three client actors and asks a moderator actor to censor words before relaying them; at the end every client sends back what it saw. The output is the same on every run because all ordering goes through the room's mailbox.

```bash
vlangc run main.vl
```

Shows: channels inside enum payloads (`Who(reply: channel<string>)`), `for m in channel` loops as actor bodies, nested functions sharing the room's state, request/reply over channels.
