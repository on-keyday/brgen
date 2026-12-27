# Refused inputs

`run.py` checks that what must not be generated is still refused, with the message and the line
that tell the user what to change. The unictest inputs only show what is generated; a refusal that
is lost (the code is made, and is wrong or does not compile) is seen here.

```bash
ninja -C built/native/Debug install                       # the tools in tool/ are used
python test/refused/run.py                                # all cases, a few seconds
python test/refused/run.py --case match_member_name       # one case
python test/refused/run.py --tool-dir <directory>         # other tools than tool/
```

Each tool of a case ends as one of:

| | |
|---|---|
| `REFUSED` | the tool stopped with the message, at the line if one is given |
| `ACCEPTED` | the tool went through: the refusal is gone, or the rule was lifted |
| `DIFFERENT` | a tool stopped, but an earlier tool, or with another message or line |

The exit code is 1 when one of them is not `REFUSED`.

## Cases

`cases.json` lists, for each case:

| key | |
|---|---|
| `name` | the name for `--case` |
| `source` | the `.bgn`, relative to this directory (`cases/`) |
| `tool` | `src2json`, `ebmgen` or `ebm2<lang>`, or a list of `ebm2<lang>` that must all stop |
| `message` | a part of the message |
| `line` | optional: the line of the `.bgn` in the message (`<file>:<line>:` of src2json and ebmgen, `(line <line>, column ...)` of a generator) |
| `ebmgen_args` | optional: more arguments of ebmgen |

The first line of each `.bgn` says why it is refused. A rule that only some generators have lists
only those: `match_member_name` is not refused by ebm2kotlin, ebm2dart and ebm2scala yet.
