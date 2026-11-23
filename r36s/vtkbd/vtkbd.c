/*
 * vtkbd - switch the text console's own keyboard input off (or back on).
 *
 * FastECU-R36S: the gamepad helper's virtual keyboard also reaches the text console under the
 * menu, which printed button presses ("^[[A" ...) in the gaps between screens and at power-off.
 * The menu, FastECU and Tune Manager read the buttons themselves, so the console keyboard isn't
 * needed. Same thing the menu (sway) does while it runs: KDSKBMODE K_OFF.
 *
 *   vtkbd off [/dev/ttyN]   keyboard off + throw away keys already waiting  (default /dev/tty1)
 *   vtkbd on  [/dev/ttyN]   back to normal (UTF-8)
 *
 * Build (in the R36S chroot):  gcc -O2 -o vtkbd vtkbd.c
 */
#include <fcntl.h>
#include <linux/kd.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 2 || (strcmp(argv[1], "off") && strcmp(argv[1], "on")))
    {
        fprintf(stderr, "usage: vtkbd off|on [/dev/ttyN]\n");
        return 2;
    }
    const char *tty = argc > 2 ? argv[2] : "/dev/tty1";
    int fd = open(tty, O_RDWR | O_NOCTTY);
    if (fd < 0)
    {
        perror(tty);
        return 1;
    }
    int mode = strcmp(argv[1], "on") == 0 ? K_UNICODE : K_OFF;
    if (ioctl(fd, KDSKBMODE, mode) < 0)
    {
        perror("KDSKBMODE");
        close(fd);
        return 1;
    }
    tcflush(fd, TCIFLUSH);      /* keys that were already waiting are thrown away */
    close(fd);
    printf("vtkbd: %s keyboard %s\n", tty, argv[1]);
    return 0;
}
