# 32-reflection: calling methods by name

Lists the fields and methods of two classes with `typename`, `fieldcount`/`fieldname` and `methodcount`/`methodname`, then drives them from a text script with `invoke(obj, name, args...)`, the way a debug console or an RPC stub might. Calls through a base-class reference reach the subclass's own methods (`deck record`).

```bash
vlangc run main.vl < commands.input
```

`invoke` chooses the method by the static types of the arguments, so commands with and without an argument are two call sites. It returns an `int`, so the methods here return status codes.
