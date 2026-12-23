# Which document answers which question?

**New here? Read in this order:** [README](../README.md), then sections 1 to 5 of [DESIGN.md](DESIGN.md), then the example in section 11 of [FORMAT.md](FORMAT.md).

| Question | Document |
|---|---|
| What is vecwell? Is it for me? How do I try it? | [README.md](../README.md) |
| In which order do I read the code? What did the owner review? | [READING_GUIDE.md](READING_GUIDE.md) |
| What can I send, what comes back, and what are the limits? | [API.md](API.md). The HTTP server, the C interface and Python follow it |
| How do I call it from C? | [include/vecwell.h](../include/vecwell.h), with an example in its comments |
| How do I call it from Python? | [python/examples](../python/examples), and `help(vecwell)` |
| How does it work inside, and what can go wrong? | [DESIGN.md](DESIGN.md). Section 15 has the known limits |
| Why this way, and not the opposite? | [DECISIONS.md](DECISIONS.md) |
| What is in the files? How do I read them without vecwell? | [FORMAT.md](FORMAT.md) and [tools/read_format.py](../tools/read_format.py) |
| What does the server protect against, and what not? | [SECURITY.md](../SECURITY.md) |
| How do I build it, test it and change it? | [CONTRIBUTING.md](../CONTRIBUTING.md) |
| Which rules must the code follow? | [CODE_RULES.md](CODE_RULES.md) |
| What changed between two versions? | [CHANGELOG.md](../CHANGELOG.md) |
| What comes after version 0.1, and what did we decide against? | [NEXT.md](NEXT.md). It is a proposal |
| Whose code and data does it contain, with which license? | [extern/NOTICES.md](../extern/NOTICES.md) |
| How fast is it? How were the numbers measured? | [bench](../bench) |

These folders are notes from the work. They show how we got here, and some parts are out of date:

| Folder | What is in it |
|---|---|
| [research](research) | What we learned about Qdrant, Weaviate, Chroma, pgvector, sqlite-vec, LanceDB and others in December 2026. Start with [00-synthesis.md](research/00-synthesis.md). The reports 09 and 10 ask who needs such a store |
| [reviews](reviews) | What other agents criticized in the plan and in the code, and the answers in [RESPONSES.md](reviews/RESPONSES.md) |

**If a document and the code disagree,** one of them has a fault. Please say so: name both places. For a stored database, the code decides what is in the files.
