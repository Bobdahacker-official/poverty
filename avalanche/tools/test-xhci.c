#include <assert.h>
#include <stdio.h>
#include "../src/usb_xhci.c"

static void check_page_boundary(const void *memory, size_t length) {
  assert((page_physical(memory) & (DMA_PAGE - 1)) + length <= DMA_PAGE);
}

static void check_dma_layout(void) {
  check_page_boundary(command_trbs, sizeof(command_trbs));
  check_page_boundary(events, sizeof(events));
  assert((page_physical(control_dma) & 65535) + sizeof(control_dma) <= 65536);
  for (unsigned slot = 0; slot < SLOTS; slot++) {
    check_page_boundary(devices[slot].input, sizeof(devices[slot].input));
    check_page_boundary(devices[slot].output, sizeof(devices[slot].output));
    for (unsigned endpoint = 0; endpoint < 32; endpoint++)
      check_page_boundary(transfer_trbs[slot][endpoint],
                          sizeof(transfer_trbs[slot][endpoint]));
  }
  ring_init(&commands, command_trbs);
  for (unsigned i = 0; i < RING_SIZE - 1; i++)
    enqueue(&commands, 0, 0, 0);
  assert(commands.tail == 0 && commands.cycle == 0);
  assert(command_trbs[RING_SIZE - 1].parameter == page_physical(command_trbs));
  assert(command_trbs[RING_SIZE - 1].control == ((6u << 10) | 3));
}

static void check_port_protocols(void) {
  ports = 7;
  const uint32_t usb3[] = {0x03000002, 0x20425355, 0x0201, 3};
  protocol_ports(usb3);
  assert(port_protocols[0].slot_type == 3 && port_protocols[1].slot_type == 3);
  assert(port_protocols[0].speed[4] == 4 && port_protocols[0].speed[5] == 4);

  const uint32_t usb2[] = {0x02000002, 0x20425355, 0x30000403, 7,
    (12u << 16) | (2u << 4) | 7, (1500u << 16) | (1u << 4) | 8,
    (480u << 16) | (2u << 4) | 9};
  protocol_ports(usb2);
  assert(port_protocols[2].slot_type == 7 && port_protocols[5].slot_type == 7);
  assert(speed_id_for(3, 1) == 7 && speed_id_for(3, 2) == 8);
  assert(speed_id_for(3, 3) == 9 && speed_id_for(3, 4) == 0);

  const uint32_t invalid_range[] = {0x02000002, 0x20425355, 0x0207, 9};
  protocol_ports(invalid_range);
  assert(!port_protocols[6].major);
}

int main(void) {
  check_dma_layout();
  check_port_protocols();
  puts("PASS xHCI DMA boundaries, ring wrap, and Supported Protocol slot and speed IDs");
}
