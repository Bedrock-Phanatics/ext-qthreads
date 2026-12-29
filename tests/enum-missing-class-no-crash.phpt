--TEST--
Test that restoring an enum case when the enum class does not exist on the target thread throws Error instead of crashing
--FILE--
<?php

use pmmp\thread\Thread;
use pmmp\thread\ThreadSafeArray;

enum MissingOnChild{
	case Alpha;
}

$arr = new ThreadSafeArray();
$arr["e"] = MissingOnChild::Alpha;

$t = new class($arr) extends Thread{
	public function __construct(private ThreadSafeArray $arr){}

	public function run() : void{
		try{
			$_ = $this->arr["e"];
			echo "UNEXPECTED\n";
		}catch(\Error $e){
			echo $e->getMessage(), "\n";
		}
	}
};
$t->start(Thread::INHERIT_NONE);
$t->join();
?>
--EXPECT--
pmmpthread failed to restore enum case MissingOnChild::Alpha because either it or the class does not exist
