# NMNW link: TCP

Since spec 1.1; since 1.2 it carries [the session](session.md) that every link shares. This page is only what TCP adds. The session of 1.1, with `0x2p` in the version byte, is gone.

## Connection

The gateway listens on TCP port **7411**. The node dials it, at an address from its settings.

## Frames on the stream

```text
[ frameLength u16 ][ frame ]
```

`frameLength` counts the frame, header included, and is 10 more than `length` in its header. A receiver MUST check it before reading or allocating:

| | At least | At most |
| --- | --- | --- |
| in the login | 10 | 64 |
| in a session | 30 | 8222 |

One frame carries up to **8192** bytes of data, and is never split: `frameIndex` is 0 and `totalFrames` 1.

## What closes the connection

- A frame that breaks the rules above, does not decrypt, or whose counter is not exactly the next one. TCP keeps order, so a gap means that something was removed. There is no answer.
- Every ERROR except `REJECTED`.
- BUSY, DISCONNECT, and a CONNECT with another `nsTag`.
- A login that is not done in 5 s.

## Gateway behaviour

- A session that ends without a DISCONNECT from the node publishes its Last Will.
- One node reads slowly without holding up the others: when what waits for it passes a limit, its session ends.
