/* ide.c: unit tests for the IDE hard disk emulation

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License along
   with this program; if not, write to the Free Software Foundation, Inc.,
   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "internals.h"
#include "test.h"

#define TEST_SECTOR_LENGTH 512
#define TEST_HDF_DATA_OFFSET 0x80

/* IDE command codes (see ide.c) */
#define TEST_IDE_READ_SECTOR_RETRY 0x20
#define TEST_IDE_READ_SECTOR_NORETRY 0x21
#define TEST_IDE_WRITE_SECTOR_RETRY 0x30
#define TEST_IDE_WRITE_SECTOR_NORETRY 0x31
#define TEST_IDE_IDENTIFY_ATA 0xec
#define TEST_IDE_IDENTIFY_ATAPI 0xa1
#define TEST_IDE_EXECUTE_DEVICE_DIAGNOSTIC 0x90
#define TEST_IDE_INITIALIZE_PARAMETERS 0x91
#define TEST_IDE_UNKNOWN_COMMAND 0x55

/* Status, error and head register bits */
#define TEST_STATUS_ERR 0x01
#define TEST_STATUS_DRQ 0x08
#define TEST_STATUS_DSC 0x10
#define TEST_STATUS_DRDY 0x40
#define TEST_STATUS_BSY 0x80
#define TEST_ERROR_ABRT 0x04
#define TEST_ERROR_IDNF 0x10
#define TEST_ERROR_UNC 0x40
#define TEST_HEAD_DEV 0x10
#define TEST_HEAD_LBA 0x40

/* Every sector of a test image has a distinct, non-zero pattern. The
   sector number is mixed in with two multipliers coprime to 256 so that
   sectors 256 apart do not collide modulo 256; the pattern is fully
   distinct for every sector number used by these tests. */
static libspectrum_byte
ide_sector_pattern( libspectrum_dword sector, size_t offset )
{
  return (libspectrum_byte)( ( sector * 29 + ( sector >> 8 ) * 13 +
                               offset * 7 + 0x40 ) & 0xff );
}

static int
ide_sector_matches_pattern( const libspectrum_byte *data,
                            libspectrum_dword sector )
{
  size_t i;

  for( i = 0; i < TEST_SECTOR_LENGTH; i++ ) {
    if( data[i] != ide_sector_pattern( sector, i ) ) return 0;
  }

  return 1;
}

/* Create a new file for writing. Returns a stdio stream on success, or
   NULL with diagnostics printed (and the file removed) on failure. */
static FILE *
ide_file_create( const char *filename )
{
  FILE *file;
  int fd, open_flags = O_WRONLY | O_CREAT | O_EXCL;

#ifdef O_BINARY
  open_flags |= O_BINARY;
#endif

  fd = open( filename, open_flags, 0600 );
  if( fd < 0 ) {
    fprintf( stderr, "%s: unable to create %s: %s\n", progname, filename,
             strerror( errno ) );
    return NULL;
  }

  file = fdopen( fd, "wb" );
  if( !file ) {
    fprintf( stderr, "%s: unable to open stream for %s: %s\n", progname,
             filename, strerror( errno ) );
    close( fd );
    remove( filename );
    return NULL;
  }

  return file;
}

/* Create a raw file, used for deliberately malformed HDF images. */
static test_return_t
ide_raw_file_create( const char *filename, const void *data, size_t length )
{
  FILE *file = ide_file_create( filename );

  if( !file ) return TEST_INCOMPLETE;

  if( fwrite( data, 1, length, file ) != length ) {
    fprintf( stderr, "%s: unable to write %s\n", progname, filename );
    fclose( file );
    remove( filename );
    return TEST_INCOMPLETE;
  }

  if( fclose( file ) ) {
    fprintf( stderr, "%s: unable to close %s\n", progname, filename );
    remove( filename );
    return TEST_INCOMPLETE;
  }

  return TEST_PASS;
}

/* Create a valid HDF image. `flags' bit 0 selects 256 byte packed sectors.
   Geometry is stored in the HDF identity block and `lba' sets the LBA
   capability bit in identity word 49. If `with_data' is zero only the
   header (and any data offset padding) is written. */
static test_return_t
ide_image_create( const char *filename, int cylinders, int heads, int sectors,
                  int flags, int data_offset, int lba, int with_data )
{
  libspectrum_hdf_header header;
  libspectrum_byte sector[TEST_SECTOR_LENGTH];
  libspectrum_dword total, n;
  size_t sector_size, i, position;
  FILE *file = ide_file_create( filename );

  if( !file ) return TEST_INCOMPLETE;

  memset( &header, 0, sizeof( header ) );
  memcpy( header.signature, "RS-IDE", 6 );
  header.id = 0x1a;
  header.flags = (libspectrum_byte)flags;
  header.datastart_low = (libspectrum_byte)( data_offset & 0xff );
  header.datastart_hi = (libspectrum_byte)( ( data_offset >> 8 ) & 0xff );

  /* Identity words are stored little-endian, word by word. */
  header.drive_identity[2] = (libspectrum_byte)( cylinders & 0xff );
  header.drive_identity[3] = (libspectrum_byte)( ( cylinders >> 8 ) & 0xff );
  header.drive_identity[6] = (libspectrum_byte)( heads & 0xff );
  header.drive_identity[7] = (libspectrum_byte)( ( heads >> 8 ) & 0xff );
  header.drive_identity[12] = (libspectrum_byte)( sectors & 0xff );
  header.drive_identity[13] = (libspectrum_byte)( ( sectors >> 8 ) & 0xff );

  if( lba ) {
    /* Identity word 49, bit 0x0200. */
    header.drive_identity[98] = 0x00;
    header.drive_identity[99] = 0x02;
  }

  if( fwrite( &header, 1, sizeof( header ), file ) != sizeof( header ) ) {
    fprintf( stderr, "%s: unable to write header to %s\n", progname,
             filename );
    goto write_error;
  }

  for( position = sizeof( header ); position < (size_t)data_offset;
       position++ ) {
    if( fputc( 0, file ) == EOF ) {
      fprintf( stderr, "%s: unable to write padding to %s\n", progname,
               filename );
      goto write_error;
    }
  }

  if( with_data ) {
    sector_size = ( flags & 0x01 ) ? 256 : TEST_SECTOR_LENGTH;
    total = (libspectrum_dword)cylinders * heads * sectors;

    for( n = 0; n < total; n++ ) {
      for( i = 0; i < sector_size; i++ )
        sector[i] = ide_sector_pattern( n, i );

      if( fwrite( sector, 1, sector_size, file ) != sector_size ) {
        fprintf( stderr, "%s: unable to write sector %lu to %s\n", progname,
                 (unsigned long)n, filename );
        goto write_error;
      }
    }
  }

  if( fclose( file ) ) {
    fprintf( stderr, "%s: unable to close %s\n", progname, filename );
    remove( filename );
    return TEST_INCOMPLETE;
  }

  return TEST_PASS;

write_error:
  fclose( file );
  remove( filename );
  return TEST_INCOMPLETE;
}

/* Overwrite one word in an HDF image's identity block. */
static test_return_t
ide_image_set_identity_word( const char *filename, int index,
                             libspectrum_word value )
{
  libspectrum_byte word[2];
  long offset = (long)offsetof( libspectrum_hdf_header, drive_identity ) +
                index * 2;
  FILE *file = fopen( filename, "r+b" );

  if( !file ) {
    fprintf( stderr, "%s: unable to update %s: %s\n", progname, filename,
             strerror( errno ) );
    return TEST_INCOMPLETE;
  }

  word[0] = (libspectrum_byte)( value & 0xff );
  word[1] = (libspectrum_byte)( ( value >> 8 ) & 0xff );

  if( fseek( file, offset, SEEK_SET ) != 0 ||
      fwrite( word, 1, sizeof( word ), file ) != sizeof( word ) ) {
    fprintf( stderr, "%s: unable to write identity word to %s\n", progname,
             filename );
    fclose( file );
    return TEST_INCOMPLETE;
  }

  if( fclose( file ) ) {
    fprintf( stderr, "%s: unable to close %s\n", progname, filename );
    return TEST_INCOMPLETE;
  }

  return TEST_PASS;
}

/* Remove a test image, passing `result' through unchanged. If the removal
   fails, a passing result is escalated to TEST_FAIL so the leftover file is
   noticed, while an already failing result is left alone so that its
   original cause is not masked. */
static test_return_t
ide_image_remove( const char *filename, test_return_t result )
{
  if( remove( filename ) && errno != ENOENT ) {
    fprintf( stderr, "%s: unable to remove %s\n", progname, filename );
    return result == TEST_PASS ? TEST_FAIL : result;
  }

  return result;
}

/* Insert an image into a drive and reset the channel. Returns zero on
   success; on failure prints diagnostics and returns nonzero. */
static int
ide_insert_and_reset( libspectrum_ide_channel *chn,
                      libspectrum_ide_unit unit, const char *filename )
{
  if( libspectrum_ide_insert( chn, unit, filename ) ) {
    fprintf( stderr, "%s: %s: inserting %s failed\n", progname, __func__,
             filename ? filename : "(none)" );
    return 1;
  }

  if( libspectrum_ide_reset( chn ) ) {
    fprintf( stderr, "%s: %s: resetting channel failed\n", progname,
             __func__ );
    return 1;
  }

  return 0;
}

/* Allocate a channel, insert `filename' on the master drive and reset it.
   Returns the channel, or NULL with diagnostics printed if any step
   failed. */
static libspectrum_ide_channel *
ide_channel_with_image( const char *filename, libspectrum_ide_databus databus )
{
  libspectrum_ide_channel *chn = libspectrum_ide_alloc( databus );

  if( !chn ) {
    fprintf( stderr, "%s: %s: allocating channel failed\n", progname,
             __func__ );
    return NULL;
  }

  if( ide_insert_and_reset( chn, LIBSPECTRUM_IDE_MASTER, filename ) ) {
    libspectrum_ide_free( chn );
    return NULL;
  }

  return chn;
}

static libspectrum_byte
ide_read_register( libspectrum_ide_channel *chn,
                   libspectrum_ide_register reg )
{
  return libspectrum_ide_read( chn, reg );
}

static void
ide_write_register( libspectrum_ide_channel *chn,
                    libspectrum_ide_register reg, libspectrum_byte data )
{
  libspectrum_ide_write( chn, reg, data );
}

/* Program a CHS address. The head register is written with the LBA and DEV
   bits clear, so this always addresses the master drive. */
static void
ide_set_chs( libspectrum_ide_channel *chn, int cylinder, int head, int sector )
{
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_LOW,
                      (libspectrum_byte)( cylinder & 0xff ) );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_HIGH,
                      (libspectrum_byte)( ( cylinder >> 8 ) & 0xff ) );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE,
                      (libspectrum_byte)( head & 0x0f ) );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR,
                      (libspectrum_byte)sector );
}

static void
ide_set_lba( libspectrum_ide_channel *chn, libspectrum_dword sector )
{
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE,
                      TEST_HEAD_LBA );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_HIGH,
                      (libspectrum_byte)( ( sector >> 16 ) & 0xff ) );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_LOW,
                      (libspectrum_byte)( ( sector >> 8 ) & 0xff ) );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR,
                      (libspectrum_byte)( sector & 0xff ) );
}

static void
ide_issue_command( libspectrum_ide_channel *chn, libspectrum_byte command )
{
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS, command );
}

/* Transfer one sector through the DATA register. These helpers are valid
   only for LIBSPECTRUM_IDE_DATA16 channels: they perform exactly
   TEST_SECTOR_LENGTH one-byte accesses, which matches a 16-bit bus
   transferring one sector. A DATA8 channel needs half as many accesses and
   a DATA16_DATA2 channel delivers the high bytes through DATA2. */
static void
ide_read_data_16( libspectrum_ide_channel *chn, libspectrum_byte *data )
{
  size_t i;

  for( i = 0; i < TEST_SECTOR_LENGTH; i++ )
    data[i] = ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA );
}

static void
ide_write_data_16( libspectrum_ide_channel *chn, const libspectrum_byte *data )
{
  size_t i;

  for( i = 0; i < TEST_SECTOR_LENGTH; i++ )
    ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA, data[i] );
}

static libspectrum_word
ide_get_identity_word( const libspectrum_byte *identity, int index )
{
  return (libspectrum_word)( ( identity[ index * 2 + 1 ] << 8 ) |
                             identity[ index * 2 ] );
}

test_return_t
ide_alloc_reset_and_empty_channel( void )
{
  libspectrum_ide_channel *chn = libspectrum_ide_alloc( LIBSPECTRUM_IDE_DATA16 );
  test_return_t r = TEST_FAIL;

  if( !chn ) return TEST_INCOMPLETE;

  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );

  /* With no drives attached, reset fills the registers with 0xff. */
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR ) == 0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_LOW ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_HIGH ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );

  /* The command/status register is implemented by the device itself, so
     with no drive attached it floats to the bus pull-ups. */
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         0xff );

  /* DATA2 is an ordinary channel register, independent of the drives. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA2, 0x5a );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA2 ) == 0x5a );

  /* Register writes are visible until reset restores the idle values. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 0x12 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0x12 );

  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0xff );

  /* Inserting a NULL filename simply leaves the drive empty. */
  CHECK( libspectrum_ide_insert( chn, LIBSPECTRUM_IDE_MASTER, NULL ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) == 0 );
  CHECK( libspectrum_ide_eject( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );

  r = TEST_PASS;

done:
  libspectrum_ide_free( chn );
  return r;
}

test_return_t
ide_insert_rejects_invalid_hdf( void )
{
  const char *bad_signature = "test-ide-bad-signature.hdf";
  const char *bad_id = "test-ide-bad-id.hdf";
  const char *truncated = "test-ide-truncated.hdf";
  const char *missing = "test-ide-missing.hdf";
  libspectrum_byte header[sizeof( libspectrum_hdf_header )];
  libspectrum_ide_channel *chn = NULL;
  test_return_t r = TEST_FAIL;

  memset( header, 0, sizeof( header ) );
  memcpy( header, "XS-IDE", 6 );
  header[6] = 0x1a;
  CHECK_TEST( ide_raw_file_create( bad_signature, header,
                                   sizeof( header ) ) );

  memset( header, 0, sizeof( header ) );
  memcpy( header, "RS-IDE", 6 );
  header[6] = 0x00;
  CHECK_TEST( ide_raw_file_create( bad_id, header, sizeof( header ) ) );

  CHECK_TEST( ide_raw_file_create( truncated, "RS-I", 4 ) );

  chn = libspectrum_ide_alloc( LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  CHECK( libspectrum_ide_insert( chn, LIBSPECTRUM_IDE_MASTER,
                                 bad_signature ) ==
         LIBSPECTRUM_ERROR_CORRUPT );
  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0xff );

  CHECK( libspectrum_ide_insert( chn, LIBSPECTRUM_IDE_MASTER, bad_id ) ==
         LIBSPECTRUM_ERROR_CORRUPT );

  CHECK( libspectrum_ide_insert( chn, LIBSPECTRUM_IDE_MASTER, truncated ) ==
         LIBSPECTRUM_ERROR_UNKNOWN );

  CHECK( libspectrum_ide_insert( chn, LIBSPECTRUM_IDE_MASTER, missing ) ==
         LIBSPECTRUM_ERROR_UNKNOWN );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( bad_signature, r );
  r = ide_image_remove( bad_id, r );
  r = ide_image_remove( truncated, r );
  return r;
}

test_return_t
ide_insert_reset_and_eject( void )
{
  const char *filename = "test-ide-lifecycle.hdf";
  libspectrum_ide_channel *chn = NULL;
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 1, 1, 8, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  chn = libspectrum_ide_alloc( LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  CHECK( libspectrum_ide_insert( chn, LIBSPECTRUM_IDE_MASTER, filename ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_insert( chn, LIBSPECTRUM_IDE_SLAVE, filename ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );

  /* The ATA reset signature is presented when at least one drive is present. */
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR ) == 0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_LOW ) ==
         0x00 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_HIGH ) ==
         0x00 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         0x00 );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, TEST_HEAD_DEV );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         TEST_HEAD_DEV );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  /* Ejecting the master leaves the slave as the only present drive. */
  CHECK( libspectrum_ide_eject( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         0x00 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         0xff );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, TEST_HEAD_DEV );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  /* With no drives left, every status register returns 0xff. */
  CHECK( libspectrum_ide_eject( chn, LIBSPECTRUM_IDE_SLAVE ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         0xff );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, TEST_HEAD_DEV );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         0xff );

  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) == 0 );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_SLAVE ) == 0 );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_identify_device_fields( void )
{
  const char *filename = "test-ide-identify.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte identity[TEST_SECTOR_LENGTH];
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 3, 2, 4, 0, TEST_HDF_DATA_OFFSET,
                                1, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATA );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_DRQ ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x00 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0x00 );

  ide_read_data_16( chn, identity );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  /* Geometry copied from the HDF header. */
  CHECK( ide_get_identity_word( identity, 1 ) == 3 );
  CHECK( ide_get_identity_word( identity, 3 ) == 2 );
  CHECK( ide_get_identity_word( identity, 6 ) == 4 );

  /* Fields filled in by the IDENTIFY DEVICE command. */
  CHECK( ide_get_identity_word( identity, 53 ) == 0x0001 );
  CHECK( ide_get_identity_word( identity, 54 ) == 3 );
  CHECK( ide_get_identity_word( identity, 55 ) == 2 );
  CHECK( ide_get_identity_word( identity, 56 ) == 4 );
  CHECK( ide_get_identity_word( identity, 57 ) == 24 );
  CHECK( ide_get_identity_word( identity, 58 ) == 0 );
  CHECK( ide_get_identity_word( identity, 60 ) == 24 );
  CHECK( ide_get_identity_word( identity, 61 ) == 0 );

  /* The ATAPI IDENTIFY command takes the same path. */
  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATAPI );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_DRQ ) );
  ide_read_data_16( chn, identity );
  CHECK( ide_get_identity_word( identity, 54 ) == 3 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_identify_without_lba_and_unknown_command( void )
{
  const char *filename = "test-ide-identify-no-lba.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte identity[TEST_SECTOR_LENGTH];
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 2, 1, 4, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATA );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_DRQ ) );
  ide_read_data_16( chn, identity );

  /* Without the LBA capability bit the total sector fields stay clear. */
  CHECK( ide_get_identity_word( identity, 60 ) == 0 );
  CHECK( ide_get_identity_word( identity, 61 ) == 0 );

  /* An unsupported command aborts and reports a device error. */
  ide_issue_command( chn, TEST_IDE_UNKNOWN_COMMAND );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_ERR ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         TEST_ERROR_ABRT );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );

  /* Commands sent with no drive selected are ignored completely. */
  CHECK( libspectrum_ide_eject( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );
  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATA );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_identify_zero_configuration_word_fallback( void )
{
  const char *filename = "test-ide-identify-word0.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte identity[TEST_SECTOR_LENGTH];
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 2, 1, 4, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  /* Both identify commands use the conventional fixed-disk fallback for a
     zeroed HDF word 0, retaining the FATware-compatible ATAPI alias. */
  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATA );
  ide_read_data_16( chn, identity );
  CHECK( ide_get_identity_word( identity, 0 ) == 0x0040 );
  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATAPI );
  ide_read_data_16( chn, identity );
  CHECK( ide_get_identity_word( identity, 0 ) == 0x0040 );

  libspectrum_ide_free( chn ); chn = NULL;

  /* A non-zero configuration word is returned unchanged, including bit 15
     and bit 14. */
  CHECK_TEST( ide_image_set_identity_word( filename, 0, 0x8123 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATA );
  ide_read_data_16( chn, identity );
  CHECK( ide_get_identity_word( identity, 0 ) == 0x8123 );
  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATAPI );
  ide_read_data_16( chn, identity );
  CHECK( ide_get_identity_word( identity, 0 ) == 0x8123 );

  libspectrum_ide_free( chn ); chn = NULL;

  /* A non-zero word with bit 14 set must also be preserved, without
     forcing the historical fixed-device bit 6 to one. */
  CHECK_TEST( ide_image_set_identity_word( filename, 0, 0x4000 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATA );
  ide_read_data_16( chn, identity );
  CHECK( ide_get_identity_word( identity, 0 ) == 0x4000 );
  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATAPI );
  ide_read_data_16( chn, identity );
  CHECK( ide_get_identity_word( identity, 0 ) == 0x4000 );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_execute_device_diagnostic( void )
{
  const char *filename = "test-ide-diagnostic.hdf";
  libspectrum_ide_channel *chn = NULL;
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 2, 2, 4, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  chn = libspectrum_ide_alloc( LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  /* A diagnostic with only the master present resets its signature, reports
     no error and leaves the device ready. */
  CHECK( libspectrum_ide_insert( chn, LIBSPECTRUM_IDE_MASTER, filename ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 0x5a );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR, 0x3c );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_LOW, 0x12 );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_HIGH, 0x34 );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, 0x0e );
  ide_issue_command( chn, TEST_IDE_EXECUTE_DEVICE_DIAGNOSTIC );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR ) == 0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_LOW ) ==
         0x00 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_HIGH ) ==
         0x00 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         0x00 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );

  /* Both drives are diagnosed, and device 0 is selected on completion even
     if the command was issued while device 1 was selected. */
  CHECK( libspectrum_ide_insert( chn, LIBSPECTRUM_IDE_SLAVE, filename ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE,
                      TEST_HEAD_DEV | 0x0e );
  ide_issue_command( chn, TEST_IDE_EXECUTE_DEVICE_DIAGNOSTIC );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         0x00 );

  /* An unsupported command now affects the selected drive, proving that the
     diagnostic selected the master. */
  ide_issue_command( chn, TEST_IDE_UNKNOWN_COMMAND );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_ERR ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         TEST_ERROR_ABRT );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, TEST_HEAD_DEV );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x01 );

  /* With only the slave present, device 0 is absent and the diagnostic is
     ignored completely: no signature is re-established and the slave stays
     selected with the registers as last written. */
  CHECK( libspectrum_ide_eject( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 0x5a );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, TEST_HEAD_DEV );
  ide_issue_command( chn, TEST_IDE_EXECUTE_DEVICE_DIAGNOSTIC );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0x5a );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         TEST_HEAD_DEV );

  /* The slave is still selected, so an unsupported command aborts on the
     slave. */
  ide_issue_command( chn, TEST_IDE_UNKNOWN_COMMAND );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_ERR ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         TEST_ERROR_ABRT );

  /* Selecting the empty master position floats its device registers. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, 0x00 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0xff );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_read_sector_chs_and_multiblock( void )
{
  const char *filename = "test-ide-read-chs.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte data[TEST_SECTOR_LENGTH];
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 3, 2, 4, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  /* Read three consecutive CHS sectors: (1,1,2)-(1,1,4) = sectors 13-15. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 3 );
  ide_set_chs( chn, 1, 1, 2 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_DRQ ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x00 );

  ide_read_data_16( chn, data );
  CHECK( ide_sector_matches_pattern( data, 13 ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_DRQ ) );

  ide_read_data_16( chn, data );
  CHECK( ide_sector_matches_pattern( data, 14 ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_DRQ ) );

  ide_read_data_16( chn, data );
  CHECK( ide_sector_matches_pattern( data, 15 ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0x00 );

  /* The no-retry command uses the same sector read path. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 1 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_NORETRY );
  ide_read_data_16( chn, data );
  CHECK( ide_sector_matches_pattern( data, 0 ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_read_sector_lba_and_bounds( void )
{
  const char *filename = "test-ide-read-lba.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte data[TEST_SECTOR_LENGTH];
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 2, 2, 4, 0, TEST_HDF_DATA_OFFSET,
                                1, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  /* LBA sectors 5 and 6 are consecutive for a multiblock read. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 2 );
  ide_set_lba( chn, 5 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_DRQ ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR ) == 6 );

  ide_read_data_16( chn, data );
  CHECK( ide_sector_matches_pattern( data, 5 ) );
  ide_read_data_16( chn, data );
  CHECK( ide_sector_matches_pattern( data, 6 ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  /* The final valid LBA sector. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_lba( chn, 15 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );
  CHECK( ide_sector_matches_pattern( data, 15 ) );

  /* An out-of-range CHS request reports IDNF. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 2, 0, 1 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_ERR ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         ( TEST_ERROR_ABRT | TEST_ERROR_IDNF ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );

  /* An out-of-range LBA request reports IDNF as well. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_lba( chn, 16 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_ERR ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         ( TEST_ERROR_ABRT | TEST_ERROR_IDNF ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_read_sector_disk_errors( void )
{
  const char *filename = "test-ide-read-error.hdf";
  libspectrum_ide_channel *chn = NULL;
  test_return_t r = TEST_FAIL;

  /* Header only: the geometry is valid but the sector data is missing. */
  CHECK_TEST( ide_image_create( filename, 1, 1, 8, 0, TEST_HDF_DATA_OFFSET,
                                0, 0 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 1 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_ERR ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         ( TEST_ERROR_ABRT | TEST_ERROR_UNC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) == 0 );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_write_sector_cache_commit_and_eject( void )
{
  const char *filename = "test-ide-write.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte written[TEST_SECTOR_LENGTH];
  libspectrum_byte discarded[TEST_SECTOR_LENGTH];
  libspectrum_byte data[TEST_SECTOR_LENGTH];
  test_return_t r = TEST_FAIL;
  size_t i;

  CHECK_TEST( ide_image_create( filename, 2, 1, 4, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  for( i = 0; i < TEST_SECTOR_LENGTH; i++ )
    written[i] = (libspectrum_byte)( 0xa5 ^ i );
  for( i = 0; i < TEST_SECTOR_LENGTH; i++ )
    discarded[i] = (libspectrum_byte)( 0x3c + i );

  /* Write CHS sector (0,0,4), which is sector number 3. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 4 );
  ide_issue_command( chn, TEST_IDE_WRITE_SECTOR_RETRY );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_DRQ ) );

  ide_write_data_16( chn, written );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) != 0 );

  /* Before committing, the sector is served from the write cache. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 4 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );
  CHECK( !memcmp( data, written, TEST_SECTOR_LENGTH ) );

  CHECK( libspectrum_ide_commit( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) == 0 );

  /* Reinserting proves that the committed data reached the image. */
  CHECK( libspectrum_ide_eject( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( !ide_insert_and_reset( chn, LIBSPECTRUM_IDE_MASTER, filename ) );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 4 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );
  CHECK( !memcmp( data, written, TEST_SECTOR_LENGTH ) );

  /* A write discarded by eject must not reach the image. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 1, 0, 2 );
  ide_issue_command( chn, TEST_IDE_WRITE_SECTOR_RETRY );
  ide_write_data_16( chn, discarded );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) != 0 );

  CHECK( libspectrum_ide_eject( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) == 0 );
  CHECK( !ide_insert_and_reset( chn, LIBSPECTRUM_IDE_MASTER, filename ) );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 1, 0, 2 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );
  CHECK( ide_sector_matches_pattern( data, 5 ) );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_write_multiple_sectors_and_bounds( void )
{
  const char *filename = "test-ide-write-multiple.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte written[2][TEST_SECTOR_LENGTH];
  libspectrum_byte ignored[TEST_SECTOR_LENGTH];
  libspectrum_byte data[TEST_SECTOR_LENGTH];
  test_return_t r = TEST_FAIL;
  size_t i;

  CHECK_TEST( ide_image_create( filename, 2, 1, 4, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  for( i = 0; i < TEST_SECTOR_LENGTH; i++ ) {
    written[0][i] = (libspectrum_byte)( 0x11 + i );
    written[1][i] = (libspectrum_byte)( 0x77 ^ i );
    ignored[i] = (libspectrum_byte)i;
  }

  /* Write two consecutive CHS sectors: (0,0,2) and (0,0,3). */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 2 );
  ide_set_chs( chn, 0, 0, 2 );
  ide_issue_command( chn, TEST_IDE_WRITE_SECTOR_NORETRY );

  ide_write_data_16( chn, written[0] );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_DRQ ) );
  ide_write_data_16( chn, written[1] );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) != 0 );
  CHECK( libspectrum_ide_commit( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) == 0 );

  CHECK( libspectrum_ide_eject( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( !ide_insert_and_reset( chn, LIBSPECTRUM_IDE_MASTER, filename ) );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 2 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );
  CHECK( !memcmp( data, written[0], TEST_SECTOR_LENGTH ) );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 3 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );
  CHECK( !memcmp( data, written[1], TEST_SECTOR_LENGTH ) );

  /* A write to an out-of-range sector aborts without entering the data phase. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_lba( chn, 8 );
  ide_issue_command( chn, TEST_IDE_WRITE_SECTOR_RETRY );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_ERR ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         ( TEST_ERROR_ABRT | TEST_ERROR_IDNF ) );

  ide_write_data_16( chn, ignored );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) == 0 );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_write_256_byte_sectors_and_offset( void )
{
  const char *filename = "test-ide-256.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte source[TEST_SECTOR_LENGTH];
  libspectrum_byte data[TEST_SECTOR_LENGTH];
  libspectrum_byte *raw = NULL;
  size_t length = 0, i;
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 1, 1, 8, 0x01, 0x200, 0, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  /* Packed 256 byte sector 2 occupies the first 256 bytes of file sector 2;
     each byte is unpacked into a 16 bit word with 0xff as its high byte. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 3 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );

  for( i = 0; i < TEST_SECTOR_LENGTH; i += 2 ) {
    CHECK( data[i] == ide_sector_pattern( 2, i / 2 ) );
    CHECK( data[i + 1] == 0xff );
  }

  for( i = 0; i < TEST_SECTOR_LENGTH; i++ )
    source[i] = ( i & 0x01 ) ? 0xee : (libspectrum_byte)( i ^ 0x5a );

  /* Write the same sector: only the even bytes should be packed. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 3 );
  ide_issue_command( chn, TEST_IDE_WRITE_SECTOR_RETRY );
  ide_write_data_16( chn, source );
  CHECK( libspectrum_ide_commit( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) == 0 );

  /* Close the image so the committed bytes are visible to a separate read. */
  CHECK( libspectrum_ide_eject( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );

  CHECK( read_file( &raw, &length, filename ) == 0 );
  CHECK( length == 0x200 + 8 * 256 );

  /* The header padding remained zero. */
  for( i = sizeof( libspectrum_hdf_header ); i < 0x200; i++ )
    CHECK( raw[i] == 0 );

  /* The packed sector contains only the even source bytes. */
  for( i = 0; i < 256; i++ ) {
    CHECK( raw[0x200 + 2 * 256 + i] == source[2 * i] );
  }

  /* The following sector was not overwritten. */
  CHECK( raw[0x200 + 3 * 256] == ide_sector_pattern( 3, 0 ) );

  libspectrum_free( raw ); raw = NULL;

  CHECK( !ide_insert_and_reset( chn, LIBSPECTRUM_IDE_MASTER, filename ) );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 3 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );

  for( i = 0; i < TEST_SECTOR_LENGTH; i += 2 ) {
    CHECK( data[i] == source[i] );
    CHECK( data[i + 1] == 0xff );
  }

  r = TEST_PASS;

done:
  libspectrum_free( raw );
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_data_bus_read_variants( void )
{
  const char *filename = "test-ide-databus.hdf";
  libspectrum_ide_channel *chn = NULL;
  test_return_t r = TEST_FAIL;
  size_t i;

  CHECK_TEST( ide_image_create( filename, 1, 2, 4, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  /* 8 bit bus: only the low byte of each 16 bit word is read, and the
     data counter advances by two. */
  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA8 );
  CHECK( chn != NULL );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 2 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );

  for( i = 0; i < 256; i++ )
    CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) ==
           ide_sector_pattern( 1, 2 * i ) );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );

  libspectrum_ide_free( chn ); chn = NULL;

  /* Byte-swapped 16 bit bus: each 16 bit word is returned in reverse order. */
  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16_BYTESWAP );
  CHECK( chn != NULL );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 2 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );

  for( i = 0; i < TEST_SECTOR_LENGTH; i++ )
    CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) ==
           ide_sector_pattern( 1, i ^ 1 ) );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  libspectrum_ide_free( chn ); chn = NULL;

  /* Secondary data register: DATA returns each low byte, DATA2 the high byte. */
  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16_DATA2 );
  CHECK( chn != NULL );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 2 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );

  for( i = 0; i < 256; i++ ) {
    CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) ==
           ide_sector_pattern( 1, 2 * i ) );
    CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA2 ) ==
           ide_sector_pattern( 1, 2 * i + 1 ) );
  }

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA2 ) ==
         ide_sector_pattern( 1, 511 ) );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_byteswap_and_data2_write_paths( void )
{
  const char *filename = "test-ide-databus-write.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte written[2][TEST_SECTOR_LENGTH];
  libspectrum_byte data[TEST_SECTOR_LENGTH];
  test_return_t r = TEST_FAIL;
  size_t i;

  CHECK_TEST( ide_image_create( filename, 1, 1, 8, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  for( i = 0; i < TEST_SECTOR_LENGTH; i++ ) {
    written[0][i] = (libspectrum_byte)( 0x24 ^ ( i * 3 ) );
    written[1][i] = (libspectrum_byte)( 0xd1 + i );
  }

  /* Write sector 1 over the byte-swapped bus. */
  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16_BYTESWAP );
  CHECK( chn != NULL );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 2 );
  ide_issue_command( chn, TEST_IDE_WRITE_SECTOR_RETRY );

  for( i = 0; i < TEST_SECTOR_LENGTH; i++ )
    ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA,
                        written[0][i ^ 1] );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( libspectrum_ide_commit( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  libspectrum_ide_free( chn ); chn = NULL;

  /* Write sector 2 using DATA for the low byte and DATA2 for the high byte. */
  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16_DATA2 );
  CHECK( chn != NULL );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 3 );
  ide_issue_command( chn, TEST_IDE_WRITE_SECTOR_RETRY );

  for( i = 0; i < 256; i++ ) {
    ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA2,
                        written[1][2 * i + 1] );
    ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA,
                        written[1][2 * i] );
  }

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA2 ) ==
         written[1][511] );
  CHECK( libspectrum_ide_commit( chn, LIBSPECTRUM_IDE_MASTER ) ==
         LIBSPECTRUM_ERROR_NONE );
  libspectrum_ide_free( chn ); chn = NULL;

  /* Read both sectors back over a normal 16 bit bus. */
  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 2 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );
  CHECK( !memcmp( data, written[0], TEST_SECTOR_LENGTH ) );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 0, 0, 3 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );
  CHECK( !memcmp( data, written[1], TEST_SECTOR_LENGTH ) );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}

test_return_t
ide_initialize_device_parameters( void )
{
  const char *filename = "test-ide-init.hdf";
  const char *clamp_filename = "test-ide-init-clamp.hdf";
  libspectrum_ide_channel *chn = NULL;
  libspectrum_byte data[TEST_SECTOR_LENGTH];
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 10, 4, 8, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  /* A zero sector count is invalid. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 0 );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, 0 );
  ide_issue_command( chn, TEST_IDE_INITIALIZE_PARAMETERS );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC | TEST_STATUS_ERR ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         TEST_ERROR_ABRT );

  /* 10*4*8 = 320 sectors, 2 heads and 5 sectors per track => 32 cylinders. */
  CHECK( libspectrum_ide_reset( chn ) == LIBSPECTRUM_ERROR_NONE );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 5 );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, 1 );
  ide_issue_command( chn, TEST_IDE_INITIALIZE_PARAMETERS );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x00 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) == 5 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) == 1 );

  /* The last valid sector under the new geometry is CHS (31,1,5) = 319. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_set_chs( chn, 31, 1, 5 );
  ide_issue_command( chn, TEST_IDE_READ_SECTOR_RETRY );
  ide_read_data_16( chn, data );
  CHECK( ide_sector_matches_pattern( data, 319 ) );

  libspectrum_ide_free( chn ); chn = NULL;

  /* The old capacity is clamped to 16514064 sectors. With one head and one
     sector per track, the cylinder count is clamped to 65535. */
  CHECK_TEST( ide_image_create( clamp_filename, 65535, 16, 255, 0,
                                TEST_HDF_DATA_OFFSET, 0, 0 ) );

  chn = ide_channel_with_image( clamp_filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 1 );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, 0 );
  ide_issue_command( chn, TEST_IDE_INITIALIZE_PARAMETERS );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  ide_issue_command( chn, TEST_IDE_IDENTIFY_ATA );
  ide_read_data_16( chn, data );
  CHECK( ide_get_identity_word( data, 54 ) == 65535 );
  CHECK( ide_get_identity_word( data, 55 ) == 1 );
  CHECK( ide_get_identity_word( data, 56 ) == 1 );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  r = ide_image_remove( clamp_filename, r );
  return r;
}

test_return_t
ide_register_access_and_head_selection( void )
{
  const char *filename = "test-ide-registers.hdf";
  libspectrum_ide_channel *chn = NULL;
  test_return_t r = TEST_FAIL;

  CHECK_TEST( ide_image_create( filename, 1, 1, 8, 0, TEST_HDF_DATA_OFFSET,
                                0, 1 ) );

  chn = ide_channel_with_image( filename, LIBSPECTRUM_IDE_DATA16 );
  CHECK( chn != NULL );

  /* Ordinary registers are readable and writable. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT, 0x12 );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR, 0x34 );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_LOW, 0x56 );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_HIGH, 0x78 );
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA2, 0x9a );

  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR_COUNT ) ==
         0x12 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_SECTOR ) == 0x34 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_LOW ) ==
         0x56 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_CYLINDER_HIGH ) ==
         0x78 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA2 ) == 0x9a );

  /* FEATURE is write-only; reading the register returns the drive error. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE, 0xbc );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x01 );

  /* The device bit in the head register selects the slave drive. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, 0x1f );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         0x1f );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0xff );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         0xff );

  /* Selecting the master again brings its status back into view. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE, 0x0e );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_HEAD_DRIVE ) ==
         0x0e );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_ERROR_FEATURE ) ==
         0x01 );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_COMMAND_STATUS ) ==
         ( TEST_STATUS_DRDY | TEST_STATUS_DSC ) );

  /* Data written outside a PIO output phase is ignored. */
  ide_write_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA, 0xaa );
  CHECK( ide_read_register( chn, LIBSPECTRUM_IDE_REGISTER_DATA ) == 0xff );
  CHECK( libspectrum_ide_dirty( chn, LIBSPECTRUM_IDE_MASTER ) == 0 );

  r = TEST_PASS;

done:
  if( chn ) libspectrum_ide_free( chn );
  r = ide_image_remove( filename, r );
  return r;
}
