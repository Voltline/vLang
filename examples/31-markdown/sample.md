# vLang examples

A **small** language for *vOS*, with `spawn` and [channels](https://example.com/chan?a=1&b=2).

## Lists

- errors are values
- `try` passes them up
* and **defer** cleans up

1. build `vlangc`
2. run the examples
3. read the _issue list_

> Quotes can hold **Markdown**:
> - even lists
> - like this one

---

```vlang
func main() {
    println("<html> & friends are escaped");
}
```

Plain text with a < sign, an & and a #hash that is not a heading.
Second line of the same paragraph.
