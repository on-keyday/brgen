# The tag of a union in C

ebm2c adds a member `case_of_<f>` to a struct that holds a union. It names the case that decode
or a setter wrote, with the constants of the enum `<Format>_case` (0 is no case). Free, the getters
and encode read the case that the tag names, so a change of a field of the condition after decode
does not make them read one case as another (docs/decisions/0069-the-tag-of-a-union-in-c.md).

```bash
ninja -C built/native/Debug install       # the generators in tool/ are used
python test/union_tag/run.py              # about 30 seconds
python test/union_tag/run.py --keep       # keeps the generated headers and programs
```

`run.py` needs clang with AddressSanitizer. For each case of `CASES`:

- the input is decoded, encoded and freed as it is, with and without the tag (`--omit-union-tag`);
- with the tag, a field of the condition is changed after decode so that it chooses another case
  (or none), then the getter of that case must give NULL, encode must fail (or, when the condition
  chooses no case, write none), and free must release what decode allocated: AddressSanitizer stops
  the program at a read or a free of the wrong case, and at a leak.

Without the tag the same changes read or free the wrong case: 6 of the 8 cases stop with an error of
AddressSanitizer (`Nested` from `a` to `b` and `SameType` do not, as the cases have the same layout or
`b` is in the input).

It also checks that:

- the structs of `--omit-union-tag` have the size of those of the default with the members
  `case_of_*` taken out;
- a header with the tag (`union_tag.bgn`) and one without (`other.bgn`) build in one program.

| format | shape |
|---|---|
| TwoCases | two cases of a match: a vector the decoder allocated and bytes in the input |
| ElseCase | the case of `..` |
| Nested | a union in a case of another union |
| NestedLayout | a union in a case that holds only a match (the check of the outer case is in the inner cases), whose cases have other layouts |
| SameType | two cases of one type |
| Bits | a case in a bit group |
| OneCase | a field that is there only if its condition holds |
| Chain | a format inside of itself |
