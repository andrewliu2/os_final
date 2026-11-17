#include "fs/ext2.h"
#include "io/block_cache.h"
#include "lib/print.h"
#include "mm/vmm.h"

// A minimal, read-only ext2: enough to find and load programs.
//   Q: Which ext2 features does it leave out?
//   Q: Where does it find the superblock and the block group table?

Ext2::Ext2(StrongRef<BlockIO> device)
    : device(StrongRef<BlockIO>{new BlockCache(device, 31)}), root() {}

sync<StrongRef<Ext2>> Ext2::mount(StrongRef<BlockIO> device) {

  StrongRef<Ext2> fs{new Ext2(device)};

  SuperBlock sb;

  co_await device->read(1024, sb);
  fs->iNodeSize = sb.inode_size;
  fs->iNodesPerGroup = sb.inodes_per_group;
  fs->numberOfNodes = sb.inodes_count;
  fs->nodes.unshared() = new StrongRef<Node>[sb.inodes_count];
  fs->numberOfBlocks = sb.blocks_count;

  // Debug::printf("inodes_count %d\n",sb.inodes_count);
  // Debug::printf("blocks_count %d\n",sb.blocks_count);
  // Debug::printf("blocks_per_group %d\n",sb.blocks_per_group);
  // Debug::printf("inode_size %d\n",sb.inode_size);
  // Debug::printf("block_group_nr %d\n",sb.block_group_nr);
  // Debug::printf("first_inode %d\n",sb.first_inode);

  fs->blockSize = uint32_t(1) << (sb.log_block_size + 10);

  fs->nGroups =
      (sb.blocks_count + sb.blocks_per_group - 1) / sb.blocks_per_group;
  // Debug::printf("nGroups = %d\n",nGroups);
  ASSERT(fs->nGroups * sb.blocks_per_group >= sb.blocks_count);

  auto superBlockNumber = 1024 / fs->blockSize;
  // Debug::printf("super block number %d\n",superBlockNumber);

  auto groupTableNumber = superBlockNumber + 1;
  // Debug::printf("group table number %d\n",groupTableNumber);

  auto groupTableSize = sizeof(BlockGroup) * fs->nGroups;
  // Debug::printf("group table size %d\n",groupTableSize);

  fs->groupTable = new BlockGroup[fs->nGroups];
  auto cnt = co_await device->read_all(groupTableNumber * fs->blockSize,
                                       groupTableSize, (char *)fs->groupTable);
  ASSERT(uint64_t(cnt) == groupTableSize);

  fs->iNodeTables = new uint32_t[fs->nGroups];

  for (uint32_t i = 0; i < fs->nGroups; i++) {
    auto g = &fs->groupTable[i];

    fs->iNodeTables[i] = g->inode_table;

    // Debug::printf("group #%d\n",i);
    // Debug::printf("    block_bitmap %d\n",g->block_bitmap);
    // Debug::printf("    inode_bitmap %d\n",g->inode_bitmap);
    // Debug::printf("    inode_table %d\n",g->inode_table);
  }

  // Debug::printf("========\n");
  // Debug::printf("iNodeSize %d\n",iNodeSize);
  // Debug::printf("nGroups %d\n",nGroups);
  // Debug::printf("iNodesPerGroup %d\n",iNodesPerGroup);
  // Debug::printf("numberOfNodes %d\n",numberOfNodes);
  // Debug::printf("numberOfBlocks %d\n",numberOfBlocks);
  // Debug::printf("blockSize %d\n",blockSize);
  // for (unsigned i = 0; i < nGroups; i++) {
  //     Debug::printf("iNodeTable[%d] %d\n",i,iNodeTables[i]);
  // }

  // root = new Node(ide,2,blockSize);

  fs->root = co_await fs->get_node(2);

  // root->show("root");

  // root->entries([](uint32_t inode, char* name) {
  //     Debug::printf("%d %s\n",inode,name);
  // });

  // println(sb.uuid);
  // println(sb.volume_name);
  co_return fs;
}

Ext2::~Ext2() {
  delete[] nodes.unshared();
  delete[] iNodeTables;
  delete[] groupTable;
}

sync<StrongRef<Node>> Ext2::get_node(uint32_t number) {
  ASSERT(number > 0);
  ASSERT(number <= numberOfNodes);
  auto index = number - 1;
  auto proof = co_await nodes;
  if (proof.data()[index] != nullptr) co_return proof.data()[index];

  auto groupIndex = index / iNodesPerGroup;
  // Debug::printf("groupIndex %d\n",groupIndex);
  ASSERT(groupIndex < nGroups);
  auto indexInGroup = index % iNodesPerGroup;
  auto iTableBase = iNodeTables[groupIndex];
  ASSERT(iTableBase <= numberOfBlocks);
  // Debug::printf("iTableBase %d\n",iTableBase);
  auto nodeOffset = iTableBase * blockSize + indexInGroup * iNodeSize;
  // Debug::printf("nodeOffset %d\n",nodeOffset);

  auto out = StrongRef<Node>::make(number, blockSize, device);
  co_await device->read(nodeOffset, out->data);
  out->init_size();
  proof.data()[index] = out;
  co_return out;
}

////////////// NodeData //////////////

void NodeData::show(const char *what) {
  KPRINT("?\n", what);
  KPRINT("    mode 0x?\n", mode);
  KPRINT("    uid ?\n", Dec(uid));
  KPRINT("    gif ?\n", Dec(gid));
  KPRINT("    n_links ?\n", Dec(n_links));
  KPRINT("    n_sectors ?\n", Dec(n_sectors));
}

///////////// Node /////////////

Node::~Node() {
  Page *p = pages.unshared();
  while (p != nullptr) {
    Page *next = p->next;
    physMem.free(p->frame);
    delete p;
    p = next;
  }
}

sync<uint64_t> Node::page(uint32_t offset) {
  auto proof = co_await pages;
  for (Page *p = proof.data(); p != nullptr; p = p->next) {
    if (p->offset == offset) co_return p->frame.ppn();
  }
  PPN frame = physMem.alloc();
  uint64_t start = uint64_t(offset) * FRAME_SIZE;
  if (start < data.size_low) {
    uint32_t count = data.size_low - start;
    if (count > FRAME_SIZE) count = FRAME_SIZE;
    co_await BlockIO::read_all(uint32_t(start), count, VA{frame});
  }
  proof.data() = new Page{offset, frame, proof.data()};
  co_return frame.ppn();
}

sync<int64_t> Node::read_all(uint32_t offset, uint32_t n, char *buffer) {
  if (!co_await is_file()) co_return co_await BlockIO::read_all(offset, n, buffer);
  uint32_t size = cached_size.get();
  if (offset > size) co_return -1;
  if (n > size - offset) n = size - offset;
  uint32_t done = 0;
  while (done < n) {
    uint32_t pos = offset + done;
    uint32_t count = FRAME_SIZE - pos % FRAME_SIZE;
    if (count > n - done) count = n - done;
    PPN frame{co_await page(pos / FRAME_SIZE)};
    memcpy(buffer + done, (char *)VA{frame} + pos % FRAME_SIZE, count);
    done += count;
  }
  co_return done;
}

sync<int64_t> Node::write_cached(uint32_t offset, uint32_t n, const char *buffer) {
  uint32_t size = cached_size.get();
  if (offset > size && size % FRAME_SIZE != 0) {
    uint32_t count = FRAME_SIZE - size % FRAME_SIZE;
    if (count > offset - size) count = offset - size;
    PPN frame{co_await page(size / FRAME_SIZE)};
    memset((char *)VA{frame} + size % FRAME_SIZE, 0, count);
  }
  uint32_t done = 0;
  while (done < n) {
    uint32_t pos = offset + done;
    uint32_t count = FRAME_SIZE - pos % FRAME_SIZE;
    if (count > n - done) count = n - done;
    PPN frame{co_await page(pos / FRAME_SIZE)};
    memcpy((char *)VA{frame} + pos % FRAME_SIZE, buffer + done, count);
    done += count;
    cached_size.update(offset + done);
  }
  co_return done;
}

sync<void> Node::get_symbol(char *buffer) {
  ASSERT(co_await is_symlink());
  auto sz = co_await size_in_bytes();
  if (sz < 60) {
    memcpy(buffer, &data.direct0, sz);
  } else {
    auto cnt = co_await read_all(0, sz, buffer);
    ASSERT(cnt == sz);
  }
}

sync<void> Node::read_block(uint32_t index, char *buffer) {
  // Check the size, not n_sectors: sparse files have holes.
  //   Q: How can a file have fewer blocks than its size implies?
  ASSERT(index < (uint64_t(data.size_low) + block_size - 1) / block_size);

  auto refs_per_block = block_size / 4;

  // 0 means a hole (never written), at either level.
  uint32_t block_index = 0;

  if (index < 12) {
    uint32_t *direct = &data.direct0;
    block_index = direct[index];
  } else {
    const uint32_t roots[] = {data.indirect_1, data.indirect_2, data.indirect_3};
    uint64_t remaining = index - 12;
    uint64_t span = refs_per_block;
    unsigned depth = 1;
    while (depth < 3 && remaining >= span) {
      remaining -= span;
      span *= refs_per_block;
      depth++;
    }
    ASSERT(remaining < span);
    block_index = roots[depth - 1];
    while (depth != 0 && block_index != 0) {
      span /= refs_per_block;
      const uint32_t slot = remaining / span;
      remaining %= span;
      co_await device->read(block_index * block_size + slot * 4, block_index);
      depth--;
    }
  }

  if (block_index == 0) {
    memset(buffer, 0, block_size);
    co_return;
  }

  auto cnt =
      co_await device->read_all(block_index * block_size, block_size, buffer);
  ASSERT(cnt == block_size);
}

sync<void> Node::write_block(uint32_t, const char *) {
  MISSING();
  co_return;
}

sync<uint32_t> Node::find(const char *name) {
  uint32_t out = 0;

  co_await entries([&out, name](uint32_t number, const char *nm) {
    if (streq(name, nm)) {
      out = number;
    }
  });

  co_return out;
}

sync<uint32_t> Node::entry_count() {
  ASSERT(co_await is_dir());
  uint32_t count = 0;
  co_await entries([&count](uint32_t, const char *) { count += 1; });
  co_return count;
}

///////////// Ext2::find /////////////

sync<StrongRef<Node>> Ext2::find(StrongRef<Node> dir, const char *path) {
  ASSERT(co_await dir->is_dir());

  StrongRef<Node> node = (path[0] == '/') ? root : dir;

  while (true) {
    while (*path == '/') {
      path++;
    }
    if (*path == 0) {
      co_return node;
    }

    // node is about to be searched, so it must be a directory.
    if (!co_await node->is_dir()) {
      co_return {};
    }

    uint32_t len = 0;
    while (path[len] != 0 && path[len] != '/') {
      len++;
    }

    auto name = new char[len + 1];
    memcpy(name, (void *)path, len);
    name[len] = 0;

    uint32_t number = co_await node->find(name);
    delete[] name;

    if (number == 0) {
      co_return {};
    }
    node = co_await get_node(number);
    path += len;
  }
}
