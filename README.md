![ci status](https://github.com/tgesthuizen/BradypOS/actions/workflows/build-arm-none-eabi.yaml/badge.svg)

This is BradypOS.
A single-adress-space operating system for microcontrollers,
implementing an adapted version of the L4 kernel API.

Not to be confused:
<table>
<tr> <td> Bradypus </td> <td> BradypOS </td> </tr>
<tr> <td width="50%">

<img src="https://upload.wikimedia.org/wikipedia/commons/thumb/b/be/Bicho-pregui%C3%A7a_3.jpg/960px-Bicho-pregui%C3%A7a_3.jpg" width="100%">
</td>
<td width="50%">
<center>
<h1><pre align="center">
   .-~ ~.  ( )) (( )))
  {h  y h)////  / // )
  (``~ w``~/ )~/ ~/  }
  ( W  v  /  v   / w )
   \  V  ``    W``   )
    \   W    v    V /
     ``~=._._._.=~’’
</pre></h1>
</center>
</td>
</tr>
</table>

# What is this?

BradypOS is a full operating system, including kernel, init system and
user space.
It can run on systems without an MMU and provides features typically
associated with operating systems for general-purpose computers.

Right now, it targets the RP2040 microcontroller, an ARM Cortex-M0+
that is relatively beefy and both widely and cheaply available.
It should not be too difficult to get it ported to other
microcontrollers.

# But why?

Why perform calculations on your much more powerful laptop when you
could also use it as a terminal and do your work on the
microcontroller next to you? :)
Like many hobby operating systems targeting simple platforms, the
system has the wonderful property that you can understand the entirety
of what is happening.

# That is nice! Can I use it?

BradypOS is still in a very immature state, so you have to live with
what is there for the moment.
Also, please be aware that this is the first operating system I have
programmed.
So do not put this in your production system or live with the
consequences.

# Development

While a lot of the basic functionality is in place, there are still
many features missing from the kernel and the user space is lacking
functionality.
For the next release the following features should be implemented
(status verified against `main` at `788435b2f`):

## Kernel

- [x] Tracking of address spaces (per-AS mapping lists with mapper
  provenance and recursive unmap per L4 X.2 §4.2, `kern/memory.c`)
- [x] Enforcing of address spaces through MPU (PMSAv6 detection and
  region programming in `kern/mpu.c`, fault classification and
  pagefault IPC in `kern/fault.c`; the `itest_mpu` suite runs in CI on
  every push, see `docs/mpu-design.md`)
- [x] Implement all typed IPC items (map/grant items, simple and
  compound string items with any cacheability hint, ctrl-xfer
  accept/reject per the acceptor c bit, reserved-type rejection,
  receiver-side C-bit regeneration and atomic multi-item IPCs, all in
  `kern/syscall/ipc.c`; covered by the `itest_payctl`, `itest_pcomp`,
  `itest_pshint`, `itest_pctrl`, `itest_presvd` and `itest_pgrant`
  suites. Scatter-on-receive -- compound receiver buffer descriptors --
  still returns a clean error instead of scattering)
- [x] Implement IRQ threads (IRQs delivered as IPC, `kern/irq.c`;
  the pl011 driver is purely IRQ-driven; covered by the `itest_irq`
  suite)
- [x] Un-implement pause state from threads and rework scheduling
  (`TS_PAUSED` / `pause_thread()` / `KALARM_UNPAUSE` removed;
  `L4_thread_switch` / `L4_yield` now only round-robin the scheduler
  per L4 X.2, with no timed suspension; covered by
  `itest_kipc.thread_switch_semantics`)

## User space

- [x] Add basic commands to shell (`bsh` builtins: `cd`, `pwd`, `ls`,
  `exec`)
- [x] Implement a driver for the serial port (pl011 on UART0,
  IRQ-driven)
- [x] Port newlib to support standard, hosted C programs (pure-CMake
  newlib 4.4.0 in `lib/newlib` with the `lib/newlib-bradypos` syscall
  layer; see `usr/hello` for an example and `tests/itest_libc.c` for
  the conformance suite)

# Acknowledgments

A lot design decisions were... inspired by the very good, but dead [F9
Microkernel](https://github.com/f9micro/f9-kernel) project.
The F9 microkernel was also involved in forming the idea for this
project.

Thanks to Nadia for designing the ASCII-art sloth.
